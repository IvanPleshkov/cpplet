#include "ir/lower_internal.h"

#include <algorithm>
#include <functional>

#include "ir/arith_conv.h"
#include "ir/callable_select.h"
#include "ir/exception_rules.h"
#include "ir/result_lend.h"
#include "semantics/aggregate.h"
#include "semantics/canonical_name.h"
#include "semantics/operand_validity.h"
#include "semantics/overload_internal.h"
#include "semantics/resolve_auto.h"
#include "parser/rule_helpers.h"
#include "semantics/validate_aggregate_init.h"
#include "semantics/validate_const_correctness.h"
#include "semantics/validate_member_access.h"
#include "semantics/validate_placeholders.h"
#include "semantics/value_category.h"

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
//   lower_structured_binding_decl — `auto [a, b, c] = init;`
//                                 desugar.
//   unwrap_for_match            — peel cv/ref for catch-clause type
//                                 matching.
//   class_of_catch_type         — receiver class from a catch-clause
//                                 type spec.

namespace ir {
namespace detail {

namespace {

// True iff `x` is one of the shapes `bind_ref` (lower_internal.h) emits
// to bind a reference — i.e. a node whose runtime payload is a `Value*`
// designating storage, not the value itself. Used by `lower_return`'s
// #765 read-through net.
//
// `bind_ref` has THREE result forms, not one:
//   * `UnaryOp AddrOf`                      — the direct lvalue bind;
//   * `Ternary(cond, <bind>, <bind>)`       — a glvalue ternary, bound
//     per arm ([expr.cond]/4-9, the `std::min`/`clamp` shapes);
//   * `ExprBlock{ Construct; &tmp }`        — #451/#853, class temps
//     only, which `lower_return`'s `ret_t != Struct` gate excludes, so
//     it is deliberately NOT matched here.
//
// The `Reference`-type gate at every level is what keeps this narrow.
// An `AddrOf` built to take an ADDRESS (`return &x;`, `&S::m`, the
// array-to-pointer decay in `to_rvalue`) is typed `Pointer(T)`, not
// `Reference(T)`, and is rejected. This predicate is strictly narrower
// than "any reference-typed node", the spelling that regressed
// reference-typed `BinaryOp`s (`std::plus` and friends — 14 unit tests
// plus tests/std/functional/typed_functor.in): a BinaryOp matches no
// arm here.
bool is_ref_bind_shape(const IrNode* x) {
    if (!x || !x->type || x->type->kind != TypeKind::Reference) {
        return false;
    }
    if (x->kind == IrKind::UnaryOp && x->un_op == UnOp::AddrOf) return true;
    if (x->kind == IrKind::Ternary && x->children.size() == 3) {
        return is_ref_bind_shape(x->children[1].get())
            && is_ref_bind_shape(x->children[2].get());
    }
    return false;
}

}  // namespace

static Variable* declared_object_of(const IrNode& node);
// #2504 / #2743 — defined next to `collect_ref_bound_temps` below.
static void extend_aggregate_reference_member_temps(const IrNode& decl,
                                                    const Node& vd);
static void extend_closure_reference_capture_temps(const IrNode& decl);
static void mark_reference_member_temps(const IrNode& node, const Variable* obj,
                                        std::vector<Variable*>& marked);
static const IrNode* initializer_of_declared_object(const IrNode& decl);
static void collect_ref_bound_temps(const IrNode* e, std::vector<Variable*>& out);

// Which temporaries of the innermost full-expression frame the declaration
// `vd`, lowered to `out`, keeps alive: `lives_with_declaration` for those of
// an object, `discarded_operand_temp` for those a reference does not keep.
void Lowerer::choose_extended_temps(const IrNode& out, const Node& vd, bool static_decl) {
    const bool ref_decl = out.kind == IrKind::VarDecl && out.var_ref && out.var_ref->type
                          && out.var_ref->type->kind == TypeKind::Reference;
    if (!ref_decl) {
        extend_aggregate_reference_member_temps(out, vd);   // #2504
        extend_closure_reference_capture_temps(out);        // #2743
        if (const IrNode* init = initializer_of_declared_object(out)) {
            (void)extend_list_init_arrays(*init);
            extend_omitted_element_temps(*init);
        }
        // The array of a declared list is a variable of the declaration; its
        // elements may bind temporaries too.
        const Variable* obj = declared_object_of(out);
        if (obj && callable_select::is_initializer_list_type(obj->type) && out.kind == IrKind::Block)
            for (const auto& c : out.children)
                if (c && c->kind == IrKind::VarDecl && c->var_ref && c->var_ref->lives_with_declaration) {
                    std::vector<Variable*> marked;
                    mark_reference_member_temps(out, c->var_ref, marked);
                }
        return;
    }
    if (block_locals_.empty()) return;
    // A temporary of a discarded comma operand is not extended by
    // the reference (`ir.h` `discarded_operand_temp`) — except in
    // a range-for's `__range_K` (desugar_range_for.cpp), whose
    // for-range-initializer keeps EVERY temporary alive for the
    // whole loop ([class.temporary]/5, the fourth context: P2718).
    if (out.var_ref->name.substr(0, 8) == "__range_") {
        for (Variable* v : block_locals_.back())
            if (v) v->discarded_operand_temp = false;
    } else if (static_decl && !out.children.empty()) {
        // What `wrap_static_local_once` does not keep until exit ends with
        // the initialiser.
        extend_reference_init_temps(out.children.back().get());
        for (Variable* v : block_locals_.back())
            if (v && v->is_temp) v->discarded_operand_temp = !v->lives_with_declaration;
    } else if (!out.children.empty()) {
        // #3141 — only the temporary the reference binds is
        // extended; an argument's or a subexpression's dies here.
        mark_temps_the_reference_does_not_bind(out.children.back().get(),
                                               block_locals_.back());
    }
}

// The declaration `vd` of a coroutine local that lives in the frame member
// `member`, lowered to `decl`: the temporaries it extends leave the enclosing
// scope's list, whose cleanup runs when the resume function returns. They
// become members of the frame too (`split_suspended_stmt`), ended behind the
// ends of the local (`lower_spilled_local_end`). `locals_before`: the
// function's locals at the start of the declaration.
void Lowerer::take_extended_temps(IrNode& decl, const Node& vd, std::string_view member,
                                  std::size_t locals_before) {
    const std::string_view group = extended_temps_group(member);
    if (group.empty() || block_locals_.empty() || !current_fn_) return;
    choose_extended_temps(decl, vd, false);
    if (decl.kind == IrKind::VarDecl && decl.var_ref && decl.var_ref->type
        && decl.var_ref->type->kind == TypeKind::Reference) {
        for (Variable* v : block_locals_.back())
            if (v && v->is_temp && !v->discarded_operand_temp) v->lives_with_declaration = true;
        std::vector<Variable*> bound;
        if (!decl.children.empty()) collect_ref_bound_temps(decl.children.back().get(), bound);
        for (Variable* v : bound)
            if (v && v->is_temp) v->lives_with_declaration = true;
        // The list object of `const std::initializer_list<T>& r = {…};` has no
        // end of its own; it is not marked as a temporary.
        for (std::size_t i = locals_before; i < current_fn_->locals.size(); ++i) {
            Variable* v = current_fn_->locals[i].get();
            if (v && v != decl.var_ref && callable_select::is_initializer_list_type(v->type))
                v->lives_with_declaration = true;
        }
    }
    ExtendedTemps taken;
    for (std::size_t i = locals_before; i < current_fn_->locals.size(); ++i) {
        Variable* v = current_fn_->locals[i].get();
        if (v && v->lives_with_declaration && !v->is_static) taken.vars.push_back(v);
    }
    if (taken.vars.empty()) return;
    taken.group = group;
    std::vector<Variable*> ended;
    for (auto it = block_locals_.back().rbegin(); it != block_locals_.back().rend(); ++it)
        if (std::find(taken.vars.begin(), taken.vars.end(), *it) != taken.vars.end())
            ended.push_back(*it);
    for (Variable* v : ended) unregister_temp(v);
    IrNode* roots[1] = {&decl};
    taken.ends = emit_frame_temp_dtors(ended, roots, roots + 1, vd);
    extended_temps_ = std::move(taken);
}

IrNodePtr Lowerer::lower_stmt(const Node& n) {
    Scope* saved = current_scope_;
    if (Scope* s = st_.scope_for(&n)) current_scope_ = s;
    const bool splits = unsplit_stmt_ != &n;
    unsplit_stmt_ = nullptr;
    const std::string_view enclosing_group = suspend_group_;
    if (splits) suspend_group_ = {};
    ExtendedTemps enclosing_extended;
    std::swap(extended_temps_, enclosing_extended);
    IrNodePtr out;
    switch (n.kind) {
        case NodeKind::Block:        out = lower_block(n); break;
        case NodeKind::IfStmt:       out = lower_if(n); break;
        case NodeKind::WhileStmt:    out = lower_while(n); break;
        case NodeKind::DoStmt:       out = lower_do(n); break;
        case NodeKind::ForStmt:      out = lower_for(n); break;
        case NodeKind::SwitchStmt:   out = lower_switch(n); break;
        case NodeKind::ReturnStmt:   out = lower_return(n); break;
        case NodeKind::BreakStmt:    out = lower_break(n); break;
        case NodeKind::ContinueStmt: out = lower_continue(n); break;
        case NodeKind::GotoStmt:     out = lower_goto(n); break;
        case NodeKind::LabelStmt:    out = lower_label(n); break;
        case NodeKind::TryStmt:      out = lower_try(n); break;
        case NodeKind::ExprStmt:     out = lower_expr_stmt(n); break;
        // The empty statement (`e:;` — #565) does nothing at runtime;
        // an empty Block is the IR's no-op. For-header slots keep
        // their own EmptyStmt handling (lower_for) and never reach
        // this dispatch.
        case NodeKind::EmptyStmt:    out = make_node(IrKind::Block, n); break;
        // A stand-alone attribute statement (`[[fallthrough]];`,
        // `[[maybe_unused]];`) carries no runtime effect — the empty
        // Block no-op again (#792). The parser normally wraps it as
        // ExprStmt(AttributeList) (see lower_expr_stmt); this arm
        // covers the bare spelling, matching the two shapes
        // validate_fallthrough already accepts.
        case NodeKind::AttributeList: out = make_node(IrKind::Block, n); break;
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
            const bool static_decl = lowering_static_local_decl_;
            lowering_static_local_decl_ = false;
            if (block_locals_.empty()) { out = lower_var_decl(n); break; }
            FullExprFrame frame(*this, FrameKind::FullExpr);
            out = lower_var_decl(n);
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
            // A `const` integer or enumeration whose initializer is a
            // constant expression is usable in constant expressions
            // ([expr.const]/4), so the initializer is evaluated as one.
            if (out && out->kind == IrKind::VarDecl && out->var_ref && out->var_ref->type
                && (out->var_ref->type->kind == TypeKind::Int
                    || out->var_ref->type->kind == TypeKind::Bool)
                && !out->var_ref->type->member_of
                && out->children.size() == 1 && out->children[0] && n.children[0]
                && callable_select::declared_cv_levels(n.children[0].get()) == std::vector<unsigned>{1u}
                && const_evaluable_init(*out->children[0], true))
                out->var_ref->is_constexpr = true;
            if (out) choose_extended_temps(*out, n, static_decl);
            out = frame.close_around(std::move(out), n, /*extend=*/ref_decl);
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
            bool has_constexpr_kw = false;
            bool has_constinit_kw = false;
            bool has_extern_kw = false;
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
                    if (c->keyword_id == KeywordId::Constexpr) has_constexpr_kw = true;
                    if (c->keyword_id == KeywordId::Constinit) has_constinit_kw = true;
                    if (c->keyword_id == KeywordId::Extern) has_extern_kw = true;
                }
            }
            // #1902 — a block-scope `extern T g;` names the namespace
            // variable `g` ([basic.link]/6; scope_builder binds the block
            // name to its Declaration): it declares no object here, so it
            // gets no slot and no statement.
            if (w && has_extern_kw && w->kind == NodeKind::VarDecl
                && !(w->children.size() >= 3 && w->children[2])) {
                out = make_node(IrKind::Block, n);
                break;
            }
            if (w) {
                // A function-scope `static`/`thread_local` object has
                // static storage duration, so its scope-exit cleanup
                // must NOT land on the enclosing block. Lower the
                // wrapped declaration inside a private `block_locals_`
                // frame and take ownership of whatever it registered
                // (#640).
                const bool fn_static =
                    (has_static_kw || has_thread_local_kw) && current_fn_;
                std::unique_ptr<FullExprFrame> promo;
                if (fn_static) {
                    promo = std::make_unique<FullExprFrame>(
                        *this, FrameKind::Speculative);
                }
                // #2175 — every slot the declaration mints, by
                // watermark: a static REFERENCE's temporaries live
                // as long as it does, and not all of them join a
                // frame (a scalar 5.4.2 temporary does not), nor is
                // there only one (`flag ? gi : gj` binds a converted
                // temporary per arm).
                const std::size_t locals_before =
                    fn_static ? current_fn_->locals.size() : 0;
                const bool saved_static_decl = lowering_static_local_decl_;
                lowering_static_local_decl_ = fn_static;
                out = lower_stmt(*w);
                lowering_static_local_decl_ = saved_static_decl;
                std::vector<Variable*> decl_locals;
                if (promo) decl_locals = promo->take();
                std::vector<Variable*> init_temps;
                if (fn_static) {
                    for (std::size_t t = locals_before;
                         t < current_fn_->locals.size(); ++t) {
                        Variable* v = current_fn_->locals[t].get();
                        if (v && (v->is_temp
                                  || callable_select::is_initializer_list_type(v->type)))
                            init_temps.push_back(v);
                    }
                }
                // `static T x;` inside a function body — promote
                // the resulting Variable to persistent storage.
                // The interpreter routes its slot through a per-
                // Variable map instead of the call-frame env so
                // the address stays stable across calls and the
                // initializer runs exactly once. Required for the
                // per-template-instance tag idiom (CB-145).
                //
                // `thread_local T x;` — same stable-cell discipline
                // as `static`, but the cell lives on the Machine
                // (per-thread) rather than Shared (per-process). At
                // function scope, plain `thread_local` is implicitly
                // static-storage too; the interp's `var_storage` checks
                // `is_thread_local` first so the per-thread block wins
                // over the per-process one.
                //
                // A scalar declaration lowers to a single `VarDecl`,
                // which the interpreter already gates on first reach;
                // anything that fans out (every class type with a
                // constructor) needs the explicit once-guard built by
                // `wrap_static_local_once` (#640).
                if (fn_static) {
                    // Of one with static storage a constant evaluation may
                    // want the value before the declaration is reached, so
                    // the object is marked whatever it lowers to.
                    if (Variable* obj = has_constexpr_kw && out ? declared_object_of(*out) : nullptr)
                        obj->is_constexpr = obj->declared_constexpr = true;
                    out = wrap_static_local_once(std::move(out),
                                                 std::move(decl_locals),
                                                 std::move(init_temps), n,
                                                 has_static_kw,
                                                 has_thread_local_kw);
                }
                // [expr.const]/20 — a `constexpr` variable's
                // initializer is manifestly constant-evaluated. The
                // flag tells the interpreter to run it as a constant
                // evaluation, which is what `if consteval` inside the
                // called function keys off (#691).
                // Of a variable with static storage it is when it is a
                // constant expression.
                if (fn_static && out && out->kind == IrKind::VarDecl
                    && out->children.size() == 1 && out->children[0]
                    && const_evaluable_init(*out->children[0], !has_constexpr_kw))
                    mark_constant_evaluated(*out->children[0]);
                if (Variable* obj = has_constexpr_kw && out && !fn_static ? declared_object_of(*out) : nullptr)
                    obj->is_constexpr = obj->declared_constexpr = true;
                if (has_constinit_kw && out)
                    out->requires_constant_init = true;
            } else {
                out = make_node(IrKind::Block, n);
            }
            break;
        }
        case NodeKind::StructuredBindingDecl: {
            // #3141 — a full-expression frame of its own: the hidden
            // `__sb_N` object is re-registered with the block (it is no
            // temporary), and a temporary of the initializer the
            // reference form does not bind (a discarded comma operand,
            // an argument) dies at the end of the declaration, as for a
            // plain reference declaration. Everything else is kept with
            // the block, as before.
            if (block_locals_.empty()) {
                out = lower_structured_binding_decl(n);
                break;
            }
            FullExprFrame frame(*this, FrameKind::FullExpr);
            out = lower_structured_binding_decl(n);
            out = frame.close_around(std::move(out), n, /*extend=*/true);
            break;
        }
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
                NodePtr copied = deep_copy(*n.children[0]);
                const bool nested_assert = std::exchange(in_static_assert_, true);
                substitute_constexpr_locals(*copied);
                const Node& cond = own_synth_node(std::move(copied));   // the IR of the assertion names its nodes
                StaticAssert sa;
                sa.loc = n.start_loc;
                sa.ast_back = &n;
                // #1050 B8 — a static_assert condition is a bool
                // constant expression, never an owner. #2533 —
                // [dcl.pre]/10: it is CONTEXTUALLY CONVERTED to `bool`,
                // through the class's conversion function as a
                // condition is (`lower_condition`); read as the class
                // value, `static_assert(S{})` failed.
                sa.cond = decay(contextual_convert(
                                    to_rvalue(lower_expr(cond)),
                                    BuiltinOperand::Bool,
                                    "static_assert condition", cond),
                                "static_assert condition", n);
                // C14 / P2741 — StringLit fast-path or lowered IR.
                if (n.children.size() >= 2 && n.children[1]) {
                    const Node& m = *n.children[1];
                    if (m.kind == NodeKind::StringLit) {
                        sa.message = m.text;
                    } else {
                        NodePtr text = deep_copy(m);
                        substitute_constexpr_locals(*text);
                        sa.message_expr = to_rvalue(lower_expr(own_synth_node(std::move(text))));
                        if (!check_static_assert_message(sa.message_expr.get(), n))
                            sa.message_expr.reset();   // ill-formed: no message shown
                    }
                }
                in_static_assert_ = nested_assert;
                // #1700 — in a body that is instantiated only on use the
                // verdict waits for the use (`flush_deferred_deleted_diags`).
                if (const UnitKey u = current_unit(); !u.is_none() && unit_on_use(u))
                    static_assert_units_.emplace_back(module_->static_asserts.size(), u);
                module_->static_asserts.push_back(std::move(sa));
            }
            out = make_node(IrKind::Block, n);
            break;
        }
        case NodeKind::TypedefDecl:
        case NodeKind::UsingAliasDecl:
        case NodeKind::UsingDirective:
        case NodeKind::UsingDecl:
        case NodeKind::FuncDecl:
            // Type aliases declared inside a function body have no
            // runtime effect — the alias is consumed by name
            // lookup / scope. Emit an empty Block so lowering
            // moves on; semantics already registered the alias.
            // Same for a block-scope `using namespace N;` /
            // `using N::f;` / `using enum E;` (#384): scope_builder
            // consumed it, nothing is left to run.
            // A block-scope function declaration likewise has no
            // runtime effect (#2248).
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
        case NodeKind::CaseLabel:
        case NodeKind::DefaultLabel: {
            // A `case` / `default` that is not a DIRECT child of its
            // switch body — Duff's device (#587). `lower_switch`'s
            // pass 1 already minted the label name and emitted the
            // dispatch-chain entry that jumps here; all that is left
            // is the landing Label. It needs no child: the parser's
            // case layout is flat, so the statements the label
            // introduces are its following siblings and simply run on
            // (which is fallthrough). A label with no parked name is
            // a `case` outside any switch — still a Placeholder.
            auto it = nested_case_labels_.find(&n);
            if (it == nested_case_labels_.end()) {
                out = placeholder(n, "case label outside a switch");
                break;
            }
            auto lbl = make_node(IrKind::Label, n);
            lbl->label_name = it->second;
            out = std::move(lbl);
            break;
        }
        case NodeKind::AsmStmt:
            if (n.children.size() == 1 && n.children[0] && n.children[0]->kind == NodeKind::StringLit
                && n.children[0]->text.empty()) {
                out = make_node(IrKind::Block, n);
                break;
            }
            [[fallthrough]];
        default:
            // #979 — name the AST NodeKind instead of a bare bucket.
            out = placeholder(n, "unsupported statement kind: "
                + std::string(node_kind_name(n.kind)));
            break;
    }
    if (splits) {
        if (!suspend_group_.empty() || !extended_temps_.group.empty())
            out = split_suspended_stmt(std::move(out), suspend_group_, n);
        suspend_group_ = enclosing_group;
    }
    std::swap(extended_temps_, enclosing_extended);
    current_scope_ = saved;
    return out;
}

IrNodePtr Lowerer::lower_block(const Node& n) {
    auto out = make_node(IrKind::Block, n);
    FullExprFrame scope(*this, FrameKind::Scope);
    for (const auto& c : n.children) {
        if (c) append_stmt_flattening_labels(out->children, lower_stmt(*c));
    }
    // Scope-exit dtor calls — reverse declaration order. Lives in
    // `cleanup`, not in `children`: the interpreter's Block evaluator
    // runs `cleanup` on every exit path (normal completion, Return,
    // Break, Continue — and Throw / Goto once those land) so RAII
    // unwinding is uniform across flow statuses without each jump
    // needing to inline its own cleanup sequence.
    scope.close_scope(*out, n);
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
    // Need an addressable lvalue for the `this` arg.
    //
    // #900 — most callers hand us an expression they already ran
    // through `to_rvalue`, so a class LVALUE arrives wrapped in a
    // spurious `LValueToRValue`. Undo it: the contextual conversion
    // applies to the expression, not to a loaded copy of it. Left in
    // place, that wrapper broke both receiver shapes — through a
    // reference (`const W& r; if (r)`) `AddrOf(LValueToRValue(VarRef))`
    // reached the interpreter's lvalue switch, which has no arm for it
    // and trapped; by value it made the `materialize_if_class_prvalue`
    // below copy the object into a temp whose destructor then ran as
    // well, so one `W` was destroyed twice.
    cond = peel_lvalue_to_rvalue(std::move(cond));
    // Materialize a prvalue (class-typed call return etc.) so we can
    // take its address; existing lvalues pass through.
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

// [stmt.switch]/2 — a class-typed switch subject is contextually
// implicitly converted to an integral or enumeration type before the
// case constants are compared against it. Without this the struct's
// raw payload feeds the dispatch chain's `==` and every case compares
// false, so the switch silently takes `default:` (#587).
//
// "Contextually IMPLICITLY converted" means the candidate set is the
// one of an implicit conversion ([over.match.conv]/1), so an
// `explicit operator int` is not considered. Only Int / Bool
// destinations qualify — cpplet lowers enums onto Int, and a
// `operator double` is not an integral or enumeration type, so a
// class whose only conversion is to `double` finds none. Two DISTINCT
// integral destinations are an ambiguous conversion the standard
// rejects; leave the subject alone rather than pick one, so the
// failure stays the pre-existing shape instead of a fresh silent
// wrong value.
//
// Returns the subject untouched when it isn't class-typed, so the
// caller can apply it unconditionally.
IrNodePtr Lowerer::contextual_to_integral(IrNodePtr subj, const Node& src) {
    if (!subj || !subj->type) return subj;
    TypePtr st = subj->type;
    if (st->kind == TypeKind::Reference && st->pointee) st = st->pointee;
    if (st->kind != TypeKind::Struct || !st->class_def) return subj;
    Class* cls = st->class_def;
    // H5 r1 — the conversion functions of the class AND its bases that
    // lookup finds ([over.match.conv]/1): the emitter
    // (`apply_user_conversion`) asks the one pick, which runs an
    // inherited function on the derived object as every other scalar
    // destination does (`switch (d)` with `B::operator int` on `D : B`
    // took `default:`).
    TypePtr only = nullptr;
    for (Function* m :
         callable_select::conversion_functions_in_hierarchy(cls)) {
        if (!m) continue;
        if (!is_conversion_op(m)) continue;
        if (m->is_explicit) continue;
        // #3017 — `operator const int&()` yields an lvalue of `int`,
        // whose value is the subject (the funnel's
        // `builtin_operand_target` rule).
        const TypePtr rt = builtin_operand_target(m->return_type);
        if (!rt || (rt->kind != TypeKind::Int && rt->kind != TypeKind::Bool)) {
            continue;
        }
        if (!only) { only = rt; continue; }
        if (!same_scalar_type(only, rt)) {
            // H5 r2 — [conv]/5: two DISTINCT integral destinations
            // (now that a base's functions are candidates too: a
            // derived `operator int` beside a base `operator long`) is
            // the ambiguity the standard rejects; leaving the subject
            // alone dispatched the raw object to `default:`.
            if (deleted_call_reported_.insert(NodeKey{&src}).second) {
                std::string msg = "ambiguous conversion of class '";
                msg.append(cls->name.data(), cls->name.size());
                msg += "' to an integral type: more than one conversion "
                       "function applies ([conv]/5)";
                report_lowering_error(diag_loc(src), std::move(msg));
            }
            return subj;
        }
    }
    if (!only) return subj;
    // #1069 — `only` was picked from the NON-explicit operators just
    // above ([stmt.switch]/2's "contextually implicitly converted"),
    // so the candidate set is already the right one; `Direct` keeps
    // the helper from filtering the same set twice.
    return apply_user_conversion(std::move(subj), only, src,
                                 ConvInit::Direct);
}

// A controlling condition is a full-expression ([intro.execution]/5):
// the temporaries it materialises are destroyed as soon as its value is
// known — before the selected branch, and once per round of a loop —
// not at the enclosing block's exit, where an RAII counter or a lock
// released by a dtor has long stopped mattering (#652). There is no
// statement to hang a cleanup tail on, so the condition wraps itself:
//
//     ExprBlock{ Block{ ExprStmt(Materialize(cond)) }  // cleanup: dtors
//                LValueToRValue(VarRef __tmp) }
//
// The Materialize parks the finished condition value in a temp so the
// dtors can run before the block yields it. They go on the inner
// Block's CLEANUP list rather than inline, because `cleanup_live` is
// what skips a temp that this evaluation never bound — the untaken arm
// of `if (c ? T(1) : T(2))` would otherwise destroy an unbound slot.
//
// Every registered temp of the condition is shortened. Until the D2
// work (docs/design/by-value-param-ownership.md) this shortened only
// the temps a `Construct` had initialised, because a slot
// `make_materialize` fills with a raw value copy of a glvalue (a mixed
// conditional's lvalue arm, say) aliases the object it was copied
// from, and destroying it on time turned an invisible leak into a
// double release. That alias question now lives in ONE place —
// `make_materialize` refuses such an image a registration at all
// (`value_aliases_glvalue`) — so a registered temp is always an object
// of its own, and a by-value call result parked for a by-address
// parameter (`if (take(make()))`) dies with the condition like any
// other temporary instead of at block exit (the residue #630 deferred).

// Rewrite every reference to `from` inside `n` to `to`. Used by the
// #662 elision below to re-point a whole converting-ctor ExprBlock at
// the destination slot.
static void retarget_var(IrNode& n, Variable* from, Variable* to) {
    if (n.var_ref == from) n.var_ref = to;
    for (const auto& c : n.children) if (c) retarget_var(*c, from, to);
    for (const auto& c : n.cleanup)  if (c) retarget_var(*c, from, to);
}

// #662 — guaranteed copy elision for a class prvalue initializer.
// `init` computes its result object in a `__tmp_N` slot the lowerer
// registered for scope-exit destruction; the copy-init that follows
// then fills the DESTINATION with a raw value copy, so one ctor call
// ends up with two dtors. [dcl.init]/16.6.1 says the prvalue
// initialises the destination object directly and no temporary is
// created at all, so point the prvalue's result slot at `dst` and
// hand the now-owner-less temps back to the caller, which unregisters
// their cleanup entries.
//
// Three shapes carry a class prvalue here:
//   * `Construct` with a temp `var_ref`   — `T t = T(41);`
//   * `Ternary`   — `T t = c ? T(1) : T(2);`, both arms retargeted;
//                   only the taken arm ever constructs, and the
//                   untaken one's cleanup was already skipped by
//                   `cleanup_live`. An arm that is NOT a prvalue
//                   (a named lvalue) is left alone and keeps copying.
//   * `ExprBlock` ending in `VarRef __tmp` that the block itself
//                   declares — the converting-ctor route (#649/#544)
//                   builds `B` in a temp and yields it.
// Anything else (a call return, a member read, …) is an existing
// object, not a prvalue this lowering owns, and must keep its copy.
// The `ExprBlock{ VarDecl __tmp; …; VarRef __tmp }` shape every
// class-prvalue *statement* builder in the lowerer emits (the
// converting-ctor route #649/#544, the initializer_list ctor route,
// and the #865 `T{…}` brace fallback): the block DECLARES the slot it
// yields, so it is a prvalue THIS lowering owns rather than a read of
// somebody else's object. `bind_ref` and lower_byval.cpp's
// `classify_arg` / `expr_block_owns_tail` recognise the same shape.
// Returns the owned temp, or null when the block merely yields an
// existing object.
static Variable* expr_block_owned_temp(const IrNode& n) {
    if (n.kind != IrKind::ExprBlock || n.children.empty()) return nullptr;
    const IrNodePtr& tail = n.children.back();
    if (!tail || tail->kind != IrKind::VarRef || !tail->var_ref) {
        return nullptr;
    }
    for (std::size_t k = 0; k + 1 < n.children.size(); ++k) {
        const IrNodePtr& c = n.children[k];
        if (c && c->kind == IrKind::VarDecl && c->var_ref == tail->var_ref) {
            return tail->var_ref;
        }
    }
    return nullptr;
}

// `(n++, S(3))` — the value of a comma expression whose right operand is a
// prvalue is that prvalue ([expr.comma]/1): its place in the block, behind the
// `to_rvalue` wrapper. Null for a block that owns its slot, and for one that
// yields anything but a built object.
IrNodePtr* comma_prvalue_tail(IrNode& n) {
    if (n.kind != IrKind::ExprBlock || n.children.empty() || expr_block_owned_temp(n))
        return nullptr;
    IrNodePtr* t = &n.children.back();
    while (*t && (*t)->kind == IrKind::LValueToRValue && (*t)->children.size() == 1)
        t = &(*t)->children[0];
    if (!*t) return nullptr;
    switch ((*t)->kind) {
        case IrKind::Construct: case IrKind::Materialize: case IrKind::Ternary:
        case IrKind::ExprBlock: case IrKind::Call: case IrKind::VirtualCall:
            return t;
        default:
            return nullptr;
    }
}

IrNode& prvalue_behind_commas(IrNode& n) {
    IrNode* e = &n;
    for (;;) {
        while (e->kind == IrKind::LValueToRValue && e->children.size() == 1 && e->children[0])
            e = e->children[0].get();
        IrNodePtr* tail = comma_prvalue_tail(*e);
        if (!tail) return *e;
        e = tail->get();
    }
}

void Lowerer::elide_prvalue_into(IrNode& init, Variable* dst,
                                 std::vector<Variable*>& elided) {
    if (init.kind == IrKind::Construct) {
        if (init.var_ref && init.var_ref->is_temp && init.var_ref != dst
            && init.var_ref->type == dst->type) {
            elided.push_back(init.var_ref);
            init.var_ref = dst;
        }
        return;
    }
    if (init.kind == IrKind::Ternary && init.children.size() >= 3) {
        for (std::size_t k = 1; k < 3; ++k) {
            // #1000 — `lower_expr` runs each arm of a PRVALUE
            // conditional through `to_rvalue`, which wraps an arm of
            // lvalue KIND (the `Materialize` below) in an
            // `LValueToRValue`. Look through that wrapper so the arm's
            // own slot is what gets retargeted; the wrapper then reads
            // `dst` back, which is what the conditional yields anyway.
            IrNode* arm = init.children[k].get();
            while (arm && arm->kind == IrKind::LValueToRValue
                   && arm->children.size() == 1 && arm->children[0]) {
                arm = arm->children[0].get();
            }
            if (arm) elide_prvalue_into(*arm, dst, elided);
        }
        return;
    }
    // #1000 — `Materialize` is the fourth class-prvalue shape: it is
    // what `copy_or_move_into_slot` builds for a class whose implicit
    // copy constructor IS the bitwise copy (a user destructor, no
    // user copy/move anywhere in the subobject graph — `struct D { int
    // v; ~D(); }`). Such a slot is a distinct OBJECT with its own
    // registered destructor, so leaving it out of the elision made
    // `D d = c ? g : D(9);` build two D objects for one declaration
    // and run `~D` twice.
    if (init.kind == IrKind::Materialize) {
        if (init.var_ref && init.var_ref->is_temp && init.var_ref != dst
            && init.var_ref->type == dst->type) {
            elided.push_back(init.var_ref);
            init.var_ref = dst;
        }
        return;
    }
    if (init.kind == IrKind::ExprBlock) {
        if (IrNodePtr* tail = comma_prvalue_tail(init)) return elide_prvalue_into(**tail, dst, elided);
        // Only when THIS block owns the slot — otherwise the block is
        // just yielding somebody else's object and the copy is real.
        Variable* tmp = expr_block_owned_temp(init);
        if (!tmp || !tmp->is_temp || tmp == dst || tmp->type != dst->type) {
            return;
        }
        elided.push_back(tmp);
        retarget_var(init, tmp, dst);
        return;
    }
}

// `T{…}` of an aggregate: a class object assembled from its elements, in no
// slot of this lowering.
static bool is_aggregate_prvalue(const IrNode& n) {
    return n.kind == IrKind::Construct && !n.callee && !n.var_ref && n.class_ref;
}

// #1000 — is EVERY arm of this conditional a class prvalue that
// `elide_prvalue_into` can retarget at one destination slot of type
// `t`? Only then may a `return`'s conditional operand be rewritten to
// build straight into the return object: an arm that is NOT elidable
// (a by-value call result, a read of somebody else's object) still
// yields its own value, and retargeting the others would leave the
// destination slot unwritten on that arm's path.
bool ternary_arms_all_elidable(const IrNode& n, const TypePtr& t) {
    // The `to_rvalue` wrapper `elide_prvalue_into` looks through.
    if (n.kind == IrKind::LValueToRValue && n.children.size() == 1
        && n.children[0]) {
        return ternary_arms_all_elidable(*n.children[0], t);
    }
    if (n.kind == IrKind::Ternary) {
        return n.children.size() >= 3 && n.children[1] && n.children[2]
            && ternary_arms_all_elidable(*n.children[1], t)
            && ternary_arms_all_elidable(*n.children[2], t);
    }
    if (n.kind == IrKind::Construct || n.kind == IrKind::Materialize) {
        // An aggregate's `T{…}` names no slot: like a call's result object it
        // is put INTO the shared one (`materialize_call_arms_into`).
        if (is_aggregate_prvalue(n)) return n.type == t;
        return n.var_ref && n.var_ref->is_temp && n.var_ref->type == t;
    }
    if (n.kind == IrKind::ExprBlock) {
        if (const IrNodePtr* tail = comma_prvalue_tail(const_cast<IrNode&>(n)))
            return ternary_arms_all_elidable(**tail, t);
        Variable* v = expr_block_owned_temp(n);
        return v && v->is_temp && v->type == t;
    }
    // #3178 — a THROW arm ([expr.cond]/2.1) yields no value at all: the
    // conditional is the other arm's prvalue, and when the throw runs
    // nothing is built. Refusing it sent `Q{c ? T(4) : throw 5, 1}` to
    // the copy fallback, which destroyed the arm's temporary AND its
    // copy in the element.
    if (n.kind == IrKind::Throw) return true;
    // #1000 (round 2) — a by-value class-returning CALL (a virtual one too) is a prvalue
    // too. Its result object is built by the CALLEE and handed back as
    // a value, so it cannot be RETARGETED at the shared slot the way a
    // `Construct` can — but it can be copied INTO it
    // (`materialize_call_arms_into` below). Admitting it is what makes
    // the MIXED conditional `c ? s_ : s_.substr(n)` — the shape
    // `std::filesystem::path::filename` is written in — reach one
    // owner: without it the whole conditional fell out of the elision,
    // `make_materialize` minted a SECOND registered temp holding a
    // bitwise alias of the lvalue arm's copy, and the two cleanup
    // entries destroyed one object twice. A call returning `T&` has a
    // Reference type and is excluded by the exact type test: it names
    // somebody else's object and must keep copying.
    if (n.kind == IrKind::Call || n.kind == IrKind::VirtualCall) return n.type == t;
    return false;
}

// #1000 — see lower_internal.h. Point every arm of a class-prvalue
// conditional at ONE destination slot and revoke the per-arm slots'
// cleanup entries, so the conditional as a whole computes its result
// object exactly once, in `slot`.
Variable* Lowerer::elide_conditional_into_slot(IrNode& tern, TypePtr t,
                                              const Node& src, bool reg) {
    if (tern.kind != IrKind::Ternary || !t || t->kind != TypeKind::Struct
        || !t->class_def || !ternary_arms_all_elidable(tern, t)) {
        return nullptr;
    }
    Variable* slot = mint_temp(t, src, reg ? SlotPolicy::FullExpr
                                           : SlotPolicy::ConsumerOwns);
    if (!slot) return nullptr;
    std::vector<Variable*> elided;
    elide_prvalue_into(tern, slot, elided);
    for (Variable* e : elided) unregister_temp(e);
    materialize_call_arms_into(tern, slot, t, src);
    return slot;
}

// #1000 (round 2) — see lower_internal.h. The arms `elide_prvalue_into`
// cannot retarget: a by-value class-returning call builds its result
// object inside the CALLEE and yields it as a value. Wrap such an arm
// in `Materialize(call)` aimed at the shared slot, so that arm writes
// the returned image into the same result object every other arm
// constructs, and the conditional keeps exactly one owner.
void Lowerer::materialize_call_arms_into(IrNode& tern, Variable* slot,
                                         const TypePtr& t, const Node& src) {
    if (tern.kind != IrKind::Ternary || tern.children.size() < 3) return;
    for (std::size_t k = 1; k < 3; ++k) {
        // Peel the `to_rvalue` wrapper the same way `elide_prvalue_into`
        // does, and rewrite through the OWNING pointer so the wrapper
        // still reads the slot back.
        IrNodePtr* hole = &tern.children[k];
        while (*hole && (*hole)->kind == IrKind::LValueToRValue
               && (*hole)->children.size() == 1 && (*hole)->children[0]) {
            hole = &(*hole)->children[0];
        }
        while (IrNodePtr* tail = *hole ? comma_prvalue_tail(**hole) : nullptr) hole = tail;
        IrNode* arm = hole->get();
        if (!arm) continue;
        if (arm->kind == IrKind::Ternary) {
            materialize_call_arms_into(*arm, slot, t, src);
            continue;
        }
        if ((arm->kind != IrKind::Call && arm->kind != IrKind::VirtualCall
             && !is_aggregate_prvalue(*arm)) || arm->type != t) continue;
        auto mat = make_node(IrKind::Materialize, src);
        mat->var_ref = slot;
        mat->type = t;
        mat->children.push_back(std::move(*hole));
        *hole = std::move(mat);
    }
}

IrNodePtr Lowerer::lower_condition(const Node& cond_ast) {
    FullExprFrame frame(*this, FrameKind::FullExpr);
    // #2159 — [stmt.pre]/4: the condition is contextually converted to
    // bool, through ANY conversion function of the class (`operator
    // long`, a conversion template), not only `operator bool` by name:
    // the one contextual-conversion routine.
    IrNodePtr cond = contextual_convert(to_rvalue(lower_expr(cond_ast)),
                                        BuiltinOperand::Bool, "condition",
                                        cond_ast);
    // Every temp of the full-expression is the condition's own (see
    // above); a declared object keeps the enclosing frame's lifetime.
    std::vector<Variable*> temps = frame.close();
    // A temporary with nothing to destroy needs no scope of its own —
    // and no materialised condition slot to make one (#1050 B7: every
    // `__il_arr` registers now, `int` elements included). The destructor
    // calls are built ONCE, here, and reused below: `emit_local_dtor_
    // call` reaches `find_dtor`, which may synthesise, and a second
    // build would reorder the module's functions.
    std::vector<IrNodePtr> dtors;
    {
        std::vector<Variable*> kept;
        // #1184 — through THE closer, so the condition's temporaries are
        // stamped exactly as a statement's are; `cond` is the whole
        // full-expression this frame closed around.
        IrNode* roots[1] = {cond.get()};
        std::reverse(temps.begin(), temps.end());
        dtors = emit_frame_temp_dtors(temps, roots, roots + (cond ? 1 : 0),
                                      cond_ast, &kept);
        std::reverse(kept.begin(), kept.end());
        temps = std::move(kept);
    }
    auto give_back = [&]() { frame.give_back(temps); };
    if (temps.empty()) return cond;
    if (!cond || !cond->type) { give_back(); return cond; }
    TypePtr ct = cond->type;
    IrNodePtr mat = make_materialize(std::move(cond), ct, cond_ast);
    if (!mat || mat->kind != IrKind::Materialize || !mat->var_ref) {
        // No enclosing function to hold the temp — leave the lifetime
        // as it was rather than emitting a half-built condition.
        give_back();
        return mat;
    }
    Variable* slot = mat->var_ref;
    // Degenerate shape: the condition IS the constructed temp (a class
    // with no `operator bool`, so `contextual_to_bool` had nothing to
    // call). `make_materialize` then reuses that very slot, and running
    // its dtor here would leave the block yielding a destroyed object.
    if (std::find(temps.begin(), temps.end(), slot) != temps.end()) {
        give_back();
        return mat->children.empty() ? nullptr
                                     : std::move(mat->children[0]);
    }
    auto stmt = make_node(IrKind::ExprStmt, cond_ast);
    stmt->children.push_back(std::move(mat));
    auto scope = make_node(IrKind::Block, cond_ast);
    scope->children.push_back(std::move(stmt));
    for (auto& d : dtors) scope->cleanup.push_back(std::move(d));
    auto blk = make_node(IrKind::ExprBlock, cond_ast);
    blk->type = ct;
    blk->children.push_back(std::move(scope));
    auto vr = make_node(IrKind::VarRef, cond_ast);
    vr->var_ref = slot;
    vr->type = ct;
    blk->children.push_back(to_rvalue(std::move(vr)));
    return blk;
}

namespace {
// #2906 — the value of an `if constexpr` condition as LOWERED, when it is
// built only from constants (`sizeof(U) > 100` lowers to `IntConst 4 >
// IntConst 100`, a shape the AST fold cannot reach because it needs the
// class layout). Every operand is read through its IR TYPE: a comparison
// converts both sides to their common type by the usual arithmetic
// conversions ([expr.arith.conv], `common_int_kind_of` — the rule the
// executor uses), so `sizeof(U) > N` with `int N = -1` compares as
// `size_t` and is false. Anything else — an untyped or non-integer
// operand, a type wider than 64 bits, a call, a variable, a cast, an
// operator not listed — answers "unknown".
struct CxIfFolder {
    const ::target::TargetInfo& ti;
    TypePtr bool_t;
    bool shape(TypePtr t, unsigned& bits, bool& sgn) const {
        if (!t) return false;
        if (t->kind == TypeKind::Bool) { bits = 1; sgn = false; return true; }
        if (t->kind != TypeKind::Int || t->member_of || t->int_.field_bits) {
            return false;
        }
        bits = ti.int_rep(t->int_.kind).width_bits;
        sgn = ti.is_signed(t->int_.kind);
        return bits > 1 && bits <= 64;
    }
    // `v` converted to a type of `bits` / `sgn`, held sign- or
    // zero-extended to 64 bits by that signedness; `bits == 1` is bool.
    static std::uint64_t convert(std::uint64_t v, unsigned bits, bool sgn) {
        if (bits == 1) return v != 0 ? 1 : 0;
        if (bits >= 64) return v;
        const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
        v &= mask;
        if (sgn && (v >> (bits - 1)) != 0) v |= ~mask;
        return v;
    }
    // `out` is the value of `e` in its type `t`.
    bool fold(const IrNode& e, std::uint64_t& out, TypePtr& t) const {
        unsigned bits = 0;
        bool sgn = false;
        switch (e.kind) {
        case IrKind::IntConst:
            t = e.type;
            if (!shape(t, bits, sgn)) return false;
            out = convert(static_cast<std::uint64_t>(e.int_value), bits, sgn);
            return true;
        case IrKind::BoolConst:
            t = bool_t;
            out = e.bool_value ? 1 : 0;
            return true;
        case IrKind::UnaryOp: {
            if (e.un_op != UnOp::LogicalNot || e.children.size() != 1
                || !e.children[0]) {
                return false;
            }
            std::uint64_t v = 0;
            TypePtr vt = nullptr;
            if (!fold(*e.children[0], v, vt)) return false;
            t = bool_t;
            out = v == 0 ? 1 : 0;
            return true;
        }
        case IrKind::BinaryOp: {
            if (e.children.size() != 2 || !e.children[0] || !e.children[1]) {
                return false;
            }
            std::uint64_t a = 0, b = 0;
            TypePtr at = nullptr, bt = nullptr;
            if (!fold(*e.children[0], a, at) || !fold(*e.children[1], b, bt)) {
                return false;
            }
            t = bool_t;
            if (e.bin_op == BinOp::LogicalAnd) {
                out = (a != 0 && b != 0) ? 1 : 0;
                return true;
            }
            if (e.bin_op == BinOp::LogicalOr) {
                out = (a != 0 || b != 0) ? 1 : 0;
                return true;
            }
            // [expr.rel]/[expr.eq]: both operands in their common type.
            const std::optional<::target::IntKind> k =
                common_int_kind_of(ti, at, bt);
            if (!k) return false;
            bits = ti.int_rep(*k).width_bits;
            sgn = ti.is_signed(*k);
            if (bits <= 1 || bits > 64) return false;
            a = convert(a, bits, sgn);
            b = convert(b, bits, sgn);
            const auto sa = static_cast<std::int64_t>(a);
            const auto sb = static_cast<std::int64_t>(b);
            switch (e.bin_op) {
            case BinOp::Lt: out = sgn ? sa < sb : a < b; return true;
            case BinOp::Le: out = sgn ? sa <= sb : a <= b; return true;
            case BinOp::Gt: out = sgn ? sa > sb : a > b; return true;
            case BinOp::Ge: out = sgn ? sa >= sb : a >= b; return true;
            case BinOp::Eq: out = a == b; return true;
            case BinOp::Ne: out = a != b; return true;
            default: return false;
            }
        }
        default:
            return false;
        }
    }
};
}  // namespace

IrNodePtr Lowerer::lower_if(const Node& n) {
    if (n.children.size() < 2) return placeholder(n, "if missing parts");
    // L6 r2 — while lowering an `if constexpr`, the class-comparison
    // diagnostic stays silent (one arm is a discarded statement).
    struct ConstexprIfDepth {
        int& d;
        bool on;
        ~ConstexprIfDepth() {
            if (on) --d;
        }
    };
    const bool cx_if = n.keyword_id == KeywordId::Constexpr;
    if (cx_if) ++constexpr_if_depth_;
    ConstexprIfDepth cx_guard{constexpr_if_depth_, cx_if};
    auto out = make_node(IrKind::If, n);
    out->bool_value = cx_if;
    // C++23 P1938 `if consteval` — the parser tags the IfStmt and
    // parks the RUNTIME answer in the condition slot as a BoolLit
    // (`false` for `if consteval`, `true` for `if !consteval`).
    // Swap in the real predicate: `IsConstantEvaluated`, negated for
    // the `!consteval` spelling.
    if (n.keyword_id == KeywordId::Consteval && n.children[0]
        && n.children[0]->kind == NodeKind::BoolLit) {
        const bool negated = n.children[0]->keyword_id == KeywordId::True;
        auto pred = make_node(IrKind::IsConstantEvaluated, *n.children[0]);
        pred->type = module_->types.bool_t();
        if (negated) {
            auto neg = make_node(IrKind::UnaryOp, *n.children[0]);
            neg->un_op = UnOp::LogicalNot;
            neg->type = pred->type;
            neg->children.push_back(std::move(pred));
            pred = std::move(neg);
        }
        out->children.push_back(std::move(pred));
        out->children.push_back(lower_stmt(*n.children[1]));
        if (n.children.size() >= 3 && n.children[2]) {
            out->children.push_back(lower_stmt(*n.children[2]));
        }
        return out;
    }
    // C++17 init-statement `if (init; cond)` and the C++03 condition-
    // declaration `if (T x = e)` — `if-stmt` parks the declaration in
    // slot 0 and shifts every later slot along, so slot 0 is NOT
    // always the controlling expression (#714). The two declaration
    // forms differ in slot 1: an EXPRESSION there is the real
    // condition, a STATEMENT is already the then-branch and the
    // condition is the declared variable itself. `is_stmt_kind` and
    // `is_expr_kind` are disjoint, so a plain `if (expr)` matches
    // neither test and keeps the old indices.
    const Node* init_ast = nullptr;
    const Node* cond_ast = n.children[0].get();
    std::size_t then_i = 1;
    if (rules::is_header_stmt(cond_ast)) {
        init_ast = cond_ast;
        cond_ast = nullptr;
        if (n.children.size() >= 3 && n.children[1]
            && rules::is_expr_kind(n.children[1]->kind)) {
            cond_ast = n.children[1].get();
            then_i = 2;
        }
    }
    if (n.children.size() <= then_i || !n.children[then_i]) {
        return placeholder(n, "if missing parts");
    }
    auto lower_branches = [&](IrNodePtr cond) {
        // #2906 — an `if constexpr` whose lowered condition folds: the
        // arm it does not select is a discarded statement ([stmt.if]/2).
        // Only inside a templated entity, i.e. instance code (what
        // `lowering_error_defers` names): outside one a discarded
        // statement is still fully checked (the same paragraph).
        std::uint64_t folded = 0;
        TypePtr folded_t = nullptr;
        const CxIfFolder folder{module_->target.info,
                                module_->types.bool_t()};
        const bool templated = cx_if && lowering_error_defers();
        const bool known = templated && cond
            && folder.fold(*cond, folded, folded_t);
        // #2906 B2 — an unfoldable condition of a templated entity:
        // either arm may be the discarded one.
        const bool undecided = templated && !known;
        auto lower_arm = [&](const Node& arm, bool discarded) {
            if (discarded) ++discarded_arm_depth_;
            if (undecided) ++undecided_cx_arm_depth_;
            IrNodePtr r = lower_stmt(arm);
            if (undecided) --undecided_cx_arm_depth_;
            if (discarded) --discarded_arm_depth_;
            return r;
        };
        out->children.push_back(std::move(cond));
        // The arms that are, or may be, discarded: bit 0 the first, bit 1
        // the second (`ReachWalker::instantiated_only`).
        out->int_value = undecided ? 3 : !known ? 0 : folded == 0 ? 1 : 2;
        out->children.push_back(
            lower_arm(*n.children[then_i], known && folded == 0));
        if (n.children.size() > then_i + 1 && n.children[then_i + 1]) {
            out->children.push_back(
                lower_arm(*n.children[then_i + 1], known && folded != 0));
        }
    };

    if (!init_ast) {
        if (!cond_ast) return placeholder(n, "if missing parts");
        lower_branches(lower_condition(*cond_ast));
        return out;
    }

    // The init-statement's declaration is scoped to the if-statement,
    // so push a frame: its dtor belongs on the wrap-Block's cleanup,
    // not on the enclosing block's (same contract as `lower_for`'s
    // for-init).
    FullExprFrame scope(*this, FrameKind::Scope);
    IrNodePtr init_ir = lower_for_init(*init_ast);
    IrNodePtr cond_ir;
    if (cond_ast) {
        cond_ir = lower_condition(*cond_ast);
    } else {
        // Condition-declaration: [stmt.select]/2 makes the controlling
        // value the declared variable, contextually converted to bool.
        // `lower_var_decl` stamps the IR Variable with the VarDecl it
        // came from, which is how we find it again — `block_locals_`
        // is not the place to look, it only collects the locals that
        // need a scope-exit dtor.
        // A `constexpr` condition is DeclModifierList(constexpr,
        // VarDecl), and the Variable is stamped with the inner VarDecl
        // (#1801).
        const Node* decl_node = rules::header_var_decl(init_ast);
        Variable* decl_var = nullptr;
        if (current_fn_) {
            for (std::size_t k = current_fn_->locals.size(); k > 0; --k) {
                Variable* v = current_fn_->locals[k - 1].get();
                if (v && v->ast_back == decl_node) { decl_var = v; break; }
            }
        }
        if (!decl_var) {
            scope.drop();
            return placeholder(n, "if condition declaration did not lower");
        }
        auto vr = make_node(IrKind::VarRef, *init_ast);
        vr->var_ref = decl_var;
        vr->type = decl_var->type;
        // Convert on the LVALUE, before `to_rvalue` — `operator bool`
        // needs the object's address, and materialising an
        // `LValueToRValue` of a class value would build (and then
        // destroy) a raw copy of the just-declared variable.
        // #1050 B8 — bool after the contextual conversion, and the one
        // armed position that converts a WRONG ANSWER into a loud one
        // rather than a trap into a trap. `contextual_to_bool` cannot
        // apply a user `operator int()` (#1150 — cpplet applies no
        // conversion operator at a built-in operand position), so
        // `if (I i = mk(1))` used to read `i` BITWISE as a bool and
        // silently take the else branch (clang 42, cpplet 50 —
        // run/local/1050rv-b8/p17_ifinit_int). Refusing names it.
        // Fixing #1150 removes the refusal by removing the class.
        cond_ir = decay(contextual_convert(std::move(vr),
                                          BuiltinOperand::Bool,
                                          "if-init condition", *init_ast),
                        "if-init condition", *init_ast);
    }
    lower_branches(std::move(cond_ir));

    auto wrap = make_node(IrKind::Block, n);
    if (init_ir) wrap->children.push_back(std::move(init_ir));
    wrap->children.push_back(std::move(out));
    scope.close_scope(*wrap, n);
    return wrap;
}

IrNodePtr Lowerer::lower_while(const Node& n) {
    if (n.children.size() < 2) return placeholder(n, "while missing parts");
    // #820 — condition-declaration form `while (T b = e) body`.
    // `while-stmt` parks a synthetic VarDecl in the condition slot
    // (the same node `if-stmt` builds); `is_stmt_kind` there means the
    // declaration IS the condition. [stmt.while]/2 gives it two
    // properties the plain form does not have: `b` is in scope for the
    // whole controlled statement, and the declaration is re-executed —
    // constructed and destroyed — on EVERY iteration.
    //
    // The IR has no loop-with-declaration form, so emit the standard's
    // own equivalence as an always-true loop:
    //
    //     while (true) {
    //         T b = e;
    //         if (!bool(b)) break;
    //         body
    //     }                     // cleanup: dtor(b)
    //
    // Every exit path out of the wrapper Block — falling off the end,
    // the synthesized `break`, a `break` or `continue` written in the
    // body — unwinds through the Block's `FScope`, which runs its
    // `cleanup`, so `b`'s dtor fires exactly once per iteration. A
    // `continue` then re-enters the wrapper from the top and rebuilds
    // `b`, which is precisely the standard's `goto` back to the label.
    // A `constexpr` condition declaration is the DeclModifierList the
    // parser builds for it (#1801).
    if (n.children[0] && (rules::is_stmt_kind(n.children[0]->kind)
                          || rules::is_modified_var_decl(n.children[0].get()))) {
        const Node& decl_ast = *n.children[0];
        FullExprFrame scope(*this, FrameKind::Scope);
        IrNodePtr decl_ir = lower_stmt(decl_ast);
        const Node* decl_node = rules::header_var_decl(&decl_ast);
        Variable* decl_var = nullptr;
        if (current_fn_) {
            for (std::size_t k = current_fn_->locals.size(); k > 0; --k) {
                Variable* v = current_fn_->locals[k - 1].get();
                if (v && v->ast_back == decl_node) { decl_var = v; break; }
            }
        }
        if (!decl_var) {
            scope.drop();
            return placeholder(n, "while condition declaration did not lower");
        }
        auto vr = make_node(IrKind::VarRef, decl_ast);
        vr->var_ref = decl_var;
        vr->type = decl_var->type;
        // Convert on the LVALUE, before `to_rvalue` — `operator bool`
        // needs the object's address, and an `LValueToRValue` over a
        // class value would copy the just-declared variable.
        IrNodePtr test = to_rvalue(contextual_convert(
            std::move(vr), BuiltinOperand::Bool, "while condition",
            decl_ast));
        auto neg = make_node(IrKind::UnaryOp, decl_ast);
        neg->un_op = UnOp::LogicalNot;
        neg->type = module_->types.bool_t();
        neg->children.push_back(std::move(test));
        auto guard = make_node(IrKind::If, decl_ast);
        guard->children.push_back(std::move(neg));
        guard->children.push_back(make_node(IrKind::Break, decl_ast));

        break_ctx_.emplace_back();
        continue_ctx_.emplace_back();
        IrNodePtr body = lower_stmt(*n.children[1]);
        continue_ctx_.pop_back();
        break_ctx_.pop_back();

        auto wrap = make_node(IrKind::Block, n);
        if (decl_ir) wrap->children.push_back(std::move(decl_ir));
        wrap->children.push_back(std::move(guard));
        if (body) wrap->children.push_back(std::move(body));
        scope.close_scope(*wrap, n);

        auto loop = make_node(IrKind::While, n);
        auto always = make_node(IrKind::BoolConst, n);
        always->bool_value = true;
        always->type = module_->types.bool_t();
        loop->children.push_back(std::move(always));
        loop->children.push_back(std::move(wrap));
        return loop;
    }
    auto out = make_node(IrKind::While, n);
    // Same contextual conversion as `lower_if` — `while (opt)` on a
    // class with `operator bool()` must call it, else the interp's
    // `to_bool` sees the raw struct payload and the loop never runs
    // (#430). The wrapper also gives the condition its own
    // full-expression frame, so a temporary built to test the loop dies
    // once per round instead of accumulating until block exit (#652).
    out->children.push_back(lower_condition(*n.children[0]));
    // Empty marker: a `break` in this body targets the loop, even when
    // the loop itself sits inside a `switch`.
    break_ctx_.emplace_back();
    continue_ctx_.emplace_back();
    out->children.push_back(lower_stmt(*n.children[1]));
    continue_ctx_.pop_back();
    break_ctx_.pop_back();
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
    break_ctx_.emplace_back();
    continue_ctx_.emplace_back();
    IrNodePtr body = lower_stmt(*n.children[0]);
    continue_ctx_.pop_back();
    break_ctx_.pop_back();
    out->children.push_back(lower_condition(*n.children[1]));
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
    FullExprFrame scope(*this, FrameKind::Scope);
    auto for_node = make_node(IrKind::For, n);
    for_node->children.push_back(lower_for_init(*n.children[0]));
    const Node& cond_ast = *n.children[1];
    // Iter slot: a comma-separated post-iter
    // (`for (; cond; ++i, ++j)`) parses as `CommaExpr(++i, ++j)`.
    // The standard semantics is "evaluate each for-side-effect,
    // discard the result", so lower as a `Block` of ExprStmts
    // (no rvalue read on intermediate operands) rather than
    // wrapping in `to_rvalue` (which the Block kind doesn't
    // satisfy).
    auto lower_step = [&]() -> IrNodePtr {
        const Node& iter_ast = *n.children[2];
        if (iter_ast.kind == NodeKind::EmptyStmt
            || (iter_ast.kind == NodeKind::ExprStmt
                && iter_ast.children.empty())) {
            // Omitted iteration-expression (`for (init; cond; )`) — same
            // Placeholder trap as an omitted condition. `KForStep` runs a
            // Block-kinded step slot as a statement, so an empty Block is
            // the no-op form it already understands (CB-232).
            return make_node(IrKind::Block, iter_ast);
        } else {
            // The iteration-expression is a full-expression of its own,
            // evaluated once per round ([intro.execution]/5, D4 in
            // docs/design/by-value-param-ownership.md): its temporaries —
            // a by-value class argument's object above all — die at the
            // end of EACH round, on a wrap-Block's cleanup, not once at
            // the For's exit (which left every round but the last leaked).
            FullExprFrame stepf(*this, FrameKind::FullExpr);
            IrNodePtr step;
            // #782 — a dispatched `operator,` is one call expression, not
            // a sequence of discarded operands: the `else` arm below.
            if (iter_ast.kind == NodeKind::CommaExpr
                && !value_category::is_overloaded_comma(iter_ast)) {
                auto iter_block = make_node(IrKind::Block, iter_ast);
                for (const auto& e : iter_ast.children) {
                    if (!e) continue;
                    // #1173 — each comma operand of the iteration-expression
                    // is a discarded value of its own; `stepf` above is the
                    // frame whose cleanup runs at the end of EACH round.
                    IrNodePtr ir = own_discarded_value(lower_expr(*e), *e);
                    if (!ir) continue;
                    auto stmt = make_node(IrKind::ExprStmt, *e);
                    stmt->children.push_back(std::move(ir));
                    iter_block->children.push_back(std::move(stmt));
                }
                step = std::move(iter_block);
            } else {
                // #1173 — the iteration-expression is a discarded value.
                IrNodePtr lowered = lower_expr(iter_ast);
                if (lowered && (discarded_id_expression(*lowered)
                                || discarded_place_expression(*lowered))) {
                    // #3130 — a discarded GLVALUE (`x`, `b ? x : y`,
                    // `a[i]`) is not loaded ([expr.context]/2): it runs
                    // as the expression statement `[stmt.for]/1` makes
                    // it, whose executor evaluates the place alone.
                    auto iter_block = make_node(IrKind::Block, iter_ast);
                    auto stmt = make_node(IrKind::ExprStmt, iter_ast);
                    stmt->children.push_back(std::move(lowered));
                    iter_block->children.push_back(std::move(stmt));
                    step = std::move(iter_block);
                } else {
                    step = own_discarded_value(to_rvalue(std::move(lowered)),
                                               iter_ast);
                }
            }
            std::vector<Variable*> temps = stepf.close();
            if (!temps.empty() && step) {
                // `KForStep` runs a Block-kinded step slot as a statement.
                auto wrap = make_node(IrKind::Block, iter_ast);
                if (step->kind == IrKind::Block) {
                    wrap = std::move(step);
                } else {
                    auto stmt = make_node(IrKind::ExprStmt, iter_ast);
                    stmt->children.push_back(std::move(step));
                    wrap->children.push_back(std::move(stmt));
                }
                // #1184 — through THE closer; the roots are the step
                // statements the wrapper now owns.
                std::vector<Variable*> rev(temps.rbegin(), temps.rend());
                std::vector<IrNode*> roots;
                for (const auto& c : wrap->children) roots.push_back(c.get());
                for (auto& dtor : emit_frame_temp_dtors(
                         rev, roots.data(), roots.data() + roots.size(),
                         iter_ast, nullptr)) {
                    wrap->cleanup.push_back(std::move(dtor));
                }
                step = std::move(wrap);
            }
            return step;
        }
    };
    // #2834 — a condition DECLARATION, `for (init; T k = e; iter)`
    // ([stmt.for]/1 → [stmt.pre]/1 `condition`). [stmt.for]/1 makes
    // the loop `{ init while (T k = e) { body iter; } }` with a
    // `continue` in `body` running `iter`, and [stmt.while]/2 makes
    // that `while` declare, test and destroy `k` on EVERY round. So,
    // as `lower_while`'s declaration arm does, emit
    //
    //     { init                                // `scope`
    //       while (true) {
    //           { T k = e;                      // `round`: dtor(k)
    //             if (!k) break;
    //             body
    //           step:                           // `continue` lands here
    //             iter; } } }
    //
    // `iter` runs while `k` is alive and may name it; `k` dies at the
    // end of the round, after `iter` (clang's order; g++ destroys it
    // before `iter`). An IR `For` cannot carry this: its step slot
    // runs after the body's scope has closed.
    if (cond_ast.kind == NodeKind::VarDecl) {
        IrNodePtr init_ir = std::move(for_node->children.back());
        // The prefix must be one no other label producer mints: the
        // counter restarts per function, and the coroutine flattener
        // (lower_coroutines.cpp `flatten_for_with_co`) names its own
        // labels `__for_step_K` from a GLOBAL counter. Sharing that
        // prefix made both `__for_step_1` in one resume body, and since
        // #587 a Goto also searches nested statements, so the flattened
        // outer loop's `continue` jumped into this inner loop and never
        // ended. Every synthesized label prefix as of this writing —
        // here: `__switch_end_`, `__case_`, `__default_`; in the
        // flattener: `__coro_resume_`, `__while_top_/end_`,
        // `__do_top_/cont_/end_`, `__sw_end_`, `__swcase_`,
        // `__for_top_/step_/end_`, `__endif_`, `__else_` — is distinct
        // from `__forcond_step_`, and none is a prefix of another that
        // a number could complete into it.
        const std::string_view step_lbl = st_.intern(
            "__forcond_step_" + std::to_string(++switch_counter_));
        FullExprFrame round(*this, FrameKind::Scope);
        IrNodePtr decl_ir = lower_stmt(cond_ast);
        Variable* decl_var = nullptr;
        if (current_fn_) {
            for (std::size_t k = current_fn_->locals.size(); k > 0; --k) {
                Variable* v = current_fn_->locals[k - 1].get();
                if (v && v->ast_back == &cond_ast) { decl_var = v; break; }
            }
        }
        if (!decl_var) {
            round.drop();
            scope.drop();
            return placeholder(n, "for condition declaration did not lower");
        }
        auto vr = make_node(IrKind::VarRef, cond_ast);
        vr->var_ref = decl_var;
        vr->type = decl_var->type;
        // Convert on the LVALUE, as `lower_while` does: `operator bool`
        // needs the object's address.
        IrNodePtr test = to_rvalue(contextual_convert(
            std::move(vr), BuiltinOperand::Bool, "for condition", cond_ast));
        auto neg = make_node(IrKind::UnaryOp, cond_ast);
        neg->un_op = UnOp::LogicalNot;
        neg->type = module_->types.bool_t();
        neg->children.push_back(std::move(test));
        auto guard = make_node(IrKind::If, cond_ast);
        guard->children.push_back(std::move(neg));
        guard->children.push_back(make_node(IrKind::Break, cond_ast));

        break_ctx_.emplace_back();
        continue_ctx_.push_back(step_lbl);
        IrNodePtr body = lower_stmt(*n.children[3]);
        continue_ctx_.pop_back();
        break_ctx_.pop_back();
        IrNodePtr step = lower_step();

        auto round_block = make_node(IrKind::Block, n);
        if (decl_ir) round_block->children.push_back(std::move(decl_ir));
        round_block->children.push_back(std::move(guard));
        if (body) round_block->children.push_back(std::move(body));
        auto label = make_node(IrKind::Label, *n.children[2]);
        label->label_name = step_lbl;
        round_block->children.push_back(std::move(label));
        if (step && step->kind != IrKind::Block) {
            auto stmt = make_node(IrKind::ExprStmt, *n.children[2]);
            stmt->children.push_back(std::move(step));
            step = std::move(stmt);
        }
        if (step) round_block->children.push_back(std::move(step));
        round.close_scope(*round_block, n);

        auto loop = make_node(IrKind::While, n);
        auto always = make_node(IrKind::BoolConst, n);
        always->bool_value = true;
        always->type = module_->types.bool_t();
        loop->children.push_back(std::move(always));
        loop->children.push_back(std::move(round_block));

        auto wrap = make_node(IrKind::Block, n);
        if (init_ir) wrap->children.push_back(std::move(init_ir));
        wrap->children.push_back(std::move(loop));
        scope.close_scope(*wrap, n);
        return wrap;
    }
    const Node* cond_expr = &cond_ast;
    if (cond_ast.kind == NodeKind::ExprStmt) {
        cond_expr = cond_ast.children.empty() ? nullptr
                                              : cond_ast.children[0].get();
    } else if (cond_ast.kind == NodeKind::EmptyStmt) {
        cond_expr = nullptr;
    }
    if (cond_expr) {
        // `for (; opt; …)` needs the same contextual conversion as
        // `if` / `while` (#430), and the same per-round full-expression
        // frame for its temporaries (#652); a missing condition lowers
        // to a non-class node and passes through untouched.
        for_node->children.push_back(lower_condition(*cond_expr));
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
    for_node->children.push_back(lower_step());
    break_ctx_.emplace_back();
    continue_ctx_.emplace_back();
    for_node->children.push_back(lower_stmt(*n.children[3]));
    continue_ctx_.pop_back();
    break_ctx_.pop_back();

    if (block_locals_.back().empty()) {
        scope.drop();
        return for_node;
    }
    // Wrap-Block scopes the for-init local to the for-statement.
    // The dtor goes into the wrap's `cleanup`, so it fires whether
    // the For exits normally, via break, or propagates Return out.
    auto wrap = make_node(IrKind::Block, n);
    wrap->children.push_back(std::move(for_node));
    scope.close_scope(*wrap, n);
    return wrap;
}

namespace {

// Statement kinds a `case` label can legally hide inside — an inner
// block, a loop body, an `if` branch (Duff's device, #587). A nested
// `switch` owns its own case labels and is deliberately NOT descended
// into; neither is a `try` (jumping into a try block or a handler is
// ill-formed, [stmt.dcl] / [except.handle]/15).
bool is_case_nesting_stmt(NodeKind k) {
    switch (k) {
        case NodeKind::Block:
        case NodeKind::IfStmt:
        case NodeKind::WhileStmt:
        case NodeKind::DoStmt:
        case NodeKind::ForStmt:
        case NodeKind::RangeForStmt:
        case NodeKind::LabelStmt:
            return true;
        default:
            return false;
    }
}

// Pre-order walk gathering every `case` / `default` label BELOW
// `stmt` (never `stmt`'s own direct-child labels — the caller handles
// those). Source order, so the dispatch chain keeps reading top to
// bottom.
void collect_nested_case_labels(const Node& stmt,
                                std::vector<const Node*>& out) {
    for (const auto& ch : stmt.children) {
        if (!ch) continue;
        if (ch->kind == NodeKind::CaseLabel
            || ch->kind == NodeKind::DefaultLabel) {
            out.push_back(ch.get());
            continue;
        }
        if (is_case_nesting_stmt(ch->kind)) {
            collect_nested_case_labels(*ch, out);
        }
    }
}

}  // namespace

// `switch` has no dedicated IR kind — it lowers onto Block + Goto +
// Label, which the interpreter already implements (a Goto resumes at
// a matching Label among the enclosing Block's own children — or,
// since #587, inside one of that Block's nested statements — and
// execution then just runs on, which is exactly case fallthrough).
// See the shape sketch on `lower_switch`'s declaration in
// lower_internal.h.
IrNodePtr Lowerer::lower_switch(const Node& n) {
    // AST: SwitchStmt(cond, Block) — or (init-stmt, cond, Block) for
    // the C++17 `switch (init; cond)` form. The body is always last.
    if (n.children.size() < 2) return placeholder(n, "switch missing parts");
    const Node* body_ast = n.children.back().get();
    const Node* cond_ast = n.children[n.children.size() - 2].get();
    if (!body_ast || !cond_ast) return placeholder(n, "switch missing parts");
    if (body_ast->kind != NodeKind::Block) {
        return placeholder(n, "switch body is not a block");
    }
    const Node* init_ast =
        (n.children.size() >= 3) ? n.children[0].get() : nullptr;
    // #820 — condition-declaration form `switch (T w = e) { … }`.
    // `switch-stmt` parks a synthetic VarDecl in the condition slot
    // (the same node `if-stmt` builds), and [stmt.switch]/2 makes the
    // declared variable itself the subject. Distinguishing it from a
    // plain expression is the same `is_stmt_kind` test `lower_if`
    // uses; the C++17 init form is already excluded because it fills
    // three slots, not two.
    const Node* cond_decl_ast = nullptr;
    // A `constexpr` condition declaration (#1801) is the
    // DeclModifierList(constexpr, VarDecl) the parser builds for it.
    if (!init_ast && (rules::is_stmt_kind(cond_ast->kind)
                      || rules::is_modified_var_decl(cond_ast))) {
        cond_decl_ast = cond_ast;
        cond_ast = nullptr;
    }
    if (cond_ast && cond_ast->kind == NodeKind::ExprStmt
        && !cond_ast->children.empty() && cond_ast->children[0]) {
        cond_ast = cond_ast->children[0].get();
    }
    // Diagnostic/source anchor for the subject temp, whichever form.
    const Node& subj_src_ast = cond_decl_ast ? *cond_decl_ast : *cond_ast;

    const int k = ++switch_counter_;
    const std::string sfx = "_" + std::to_string(k);
    const std::string_view end_lbl = st_.intern("__switch_end" + sfx);

    auto make_goto = [&](std::string_view lbl, const Node& src) {
        auto g = make_node(IrKind::Goto, src);
        g->label_name = lbl;
        return g;
    };
    auto make_label = [&](std::string_view lbl, const Node& src) {
        auto l = make_node(IrKind::Label, src);
        l->label_name = lbl;
        return l;
    };

    auto out = make_node(IrKind::Block, n);
    // The switch's own scope: the init-statement's declaration, the
    // subject temp and every local declared in the body all live here
    // and get their dtors in this Block's cleanup tail (same contract
    // as `lower_block`).
    FullExprFrame scope(*this, FrameKind::Scope);

    // A Block init is the parser's wrapper of a structured binding
    // declaration (#2720): its locals belong to THIS scope, so it is
    // lowered the way `lower_if` / `lower_for` lower an init, not as a
    // nested compound statement.
    if (init_ast)
        out->children.push_back(init_ast->kind == NodeKind::Block
                                    ? lower_for_init(*init_ast)
                                    : lower_stmt(*init_ast));
    // The condition-declaration is a local of the switch's own scope,
    // exactly like an init-statement's: emit it here so the frame
    // pushed above owns its dtor.
    if (cond_decl_ast) out->children.push_back(lower_stmt(*cond_decl_ast));

    // Subject expression — evaluated ONCE into a temp, then compared
    // against each case constant. Re-lowering it per case would
    // re-run its side effects.
    Variable* subj_var = nullptr;
    TypePtr subj_t;
    {
        // The switch condition is a full-expression ([intro.execution]/5,
        // D4 in docs/design/by-value-param-ownership.md): the class
        // temporaries it materialises (`switch (make().code())`) die once
        // the subject is parked in `subj_var`, on a wrap-Block's cleanup
        // around the subject statement — not at the switch's end (#965
        // review 1, probe q04). A condition DECLARATION keeps its own
        // VarDecl frame and leaves this one empty.
        FullExprFrame subjf(*this, FrameKind::FullExpr);
        IrNodePtr subj;
        if (cond_decl_ast) {
            // Re-find the variable `lower_var_decl` just created: it
            // stamps the IR Variable with the VarDecl it came from,
            // the same handle `lower_if`'s condition-declaration arm
            // uses. `block_locals_` is not the place to look — it only
            // collects locals that need a scope-exit dtor.
            const Node* decl_node = rules::header_var_decl(cond_decl_ast);
            Variable* decl_var = nullptr;
            if (current_fn_) {
                for (std::size_t k = current_fn_->locals.size(); k > 0; --k) {
                    Variable* v = current_fn_->locals[k - 1].get();
                    if (v && v->ast_back == decl_node) { decl_var = v; break; }
                }
            }
            if (!decl_var) {
                subjf.drop();
                scope.drop();
                return placeholder(n, "switch condition declaration did not lower");
            }
            auto vr = make_node(IrKind::VarRef, subj_src_ast);
            vr->var_ref = decl_var;
            vr->type = decl_var->type;
            subj = std::move(vr);
        } else {
            subj = lower_expr(*cond_ast);
        }
        // The contextual conversion runs on the LVALUE, before
        // `to_rvalue`: the conversion operator needs the subject's
        // address, and an `LValueToRValue` over a class value is not
        // addressable. A non-class subject passes straight through, so
        // the two-step is the same as the old single `to_rvalue`.
        subj = contextual_to_integral(std::move(subj), subj_src_ast);
        // #1050 B8 — integral after the contextual conversion; a class
        // still standing here has no conversion and is not a subject.
        subj = decay(std::move(subj), "switch subject", subj_src_ast);
        // The subject temp holds the VALUE: `switch (f())` with `f`
        // returning `T&` reads `Reference(T)` here (#2048: cpplet's own
        // `switch (*opt)` trapped under cpplet).
        subj_t = rvalue_type(subj ? subj->type : nullptr);
        if (subj && subj_t) {
            IrNodePtr mat = make_materialize(std::move(subj), subj_t, subj_src_ast);
            if (mat && mat->kind == IrKind::Materialize) subj_var = mat->var_ref;
            auto stmt = make_node(IrKind::ExprStmt, subj_src_ast);
            stmt->children.push_back(std::move(mat));
            out->children.push_back(std::move(stmt));
        }
        if (!out->children.empty() && out->children.back()) {
            out->children.back() =
                subjf.close_around(std::move(out->children.back()),
                                   subj_src_ast);
        } else {
            subjf.close();
        }
    }
    if (!subj_var) {
        scope.drop();
        return placeholder(n, "switch condition did not lower");
    }

    // #763 — enter the body Block's SCOPE by hand.
    //
    // Every other compound-statement carrier reaches its body through
    // `lower_stmt`, whose prologue pushes `st_.scope_for(&n)`. A switch
    // cannot: its labels have to end up as siblings of the dispatch
    // gotos, so pass 3 below splices `body_ast`'s children FLAT into
    // this Block and `lower_block` — and with it that scope push —
    // never runs on the body node.
    //
    // Without this, a local declared in the body (`default: … const
    // Node* p = …;`) is lowered with `current_scope_` still pointing at
    // the ENCLOSING block: `lower_var_decl`'s `find_direct` misses the
    // Declaration, so no `var_map_` entry is made, and every later use
    // of the name fails ordinary lookup too and bottoms out in the
    // "ambiguous or unresolved name" Placeholder. Untyped placeholder
    // arguments then reach the member-call re-pick, tie there, and
    // surface as the bogus "ambiguous member … non-virtual inheritance
    // yields multiple subobjects" (the #530 misnomer).
    //
    // The body Block is the scope every statement below is
    // syntactically inside, so this installs exactly what `lower_block`
    // would have. Scopes chain to their parent, so nothing that
    // resolved before stops resolving; a body-scope declaration can
    // only shadow an outer one, which is the C++ answer anyway.
    // Restored at the single exit below.
    Scope* saved_scope = current_scope_;
    if (Scope* body_scope = st_.scope_for(body_ast)) {
        current_scope_ = body_scope;
    }

    // Pass 1 — name every label, so the dispatch chain can be emitted
    // before the body statements it jumps into. A label buried inside
    // an inner block or loop (Duff's device, #587) is named here too
    // and parked in `nested_case_labels_`; pass 3 reaches it through
    // `lower_stmt`, which reads the parked name back and emits the
    // Label there. Direct children keep their child-index naming so
    // switches without nesting lower byte-identically to before.
    std::vector<std::string_view> labels(body_ast->children.size());
    std::string_view default_lbl;
    // (case-label node, its label name) in source order — the input of
    // the dispatch chain, direct and nested entries alike.
    std::vector<std::pair<const Node*, std::string_view>> dispatch;
    std::vector<const Node*> nested;
    for (std::size_t i = 0; i < body_ast->children.size(); ++i) {
        const Node* c = body_ast->children[i].get();
        if (!c) continue;
        if (c->kind == NodeKind::CaseLabel) {
            labels[i] = st_.intern("__case" + sfx + "_" + std::to_string(i));
            dispatch.emplace_back(c, labels[i]);
        } else if (c->kind == NodeKind::DefaultLabel) {
            // Duplicate `default:` is a validate_redefinitions concern;
            // here the first one wins and the rest are unreachable.
            labels[i] = st_.intern("__default" + sfx);
            if (default_lbl.empty()) default_lbl = labels[i];
        } else if (c->kind == NodeKind::TokenKw
                   && (c->keyword_id == KeywordId::Case || c->keyword_id == KeywordId::Default)) {
            // A label that the parser did not fold: a trap, or the switch passes it by.
            out->children.push_back(lower_stmt(*c));
        } else if (is_case_nesting_stmt(c->kind)) {
            collect_nested_case_labels(*c, nested);
        }
    }
    std::size_t nested_seq = body_ast->children.size();
    for (const Node* c : nested) {
        std::string_view lbl;
        if (c->kind == NodeKind::DefaultLabel) {
            lbl = st_.intern("__default" + sfx);
            if (default_lbl.empty()) default_lbl = lbl;
        } else {
            lbl = st_.intern("__case" + sfx + "_"
                             + std::to_string(nested_seq++));
            dispatch.emplace_back(c, lbl);
        }
        nested_case_labels_[c] = lbl;
    }

    // Pass 2 — the dispatch chain, in source order.
    for (const auto& entry : dispatch) {
        const Node* c = entry.first;
        if (c->children.empty() || !c->children[0]) continue;
        // `case A ... B:` (GNU) is two comparisons, `A <= x` and `x <= B`.
        const bool range = c->children.size() > 1 && c->children[1];
        IrNodePtr jump = make_goto(entry.second, *c);
        for (std::size_t end = range ? 2 : 1; end-- > 0;) {
            const Node& case_expr = *c->children[end];
            auto lhs = make_node(IrKind::VarRef, case_expr);
            lhs->var_ref = subj_var;
            lhs->type = subj_t;
            auto cmp = make_node(IrKind::BinaryOp, case_expr);
            cmp->bin_op = !range ? BinOp::Eq : end == 0 ? BinOp::Ge : BinOp::Le;
            cmp->type = module_->types.bool_t();
            // #1050 B8 — the switch subject reaches here already
            // converted to an integral by `contextual_to_integral`.
            cmp->children.push_back(decay(std::move(lhs), "case subject",
                                          case_expr));
            // A `case` constant of a different-category type than the
            // subject (`case true:` on an int, an enum's underlying int on
            // a bool) needs the same payload conversion an assignment
            // would apply, else the interpreter compares an int payload
            // against a bool one and never matches.
            // An object of a class is converted to it too ([stmt.switch]/2).
            IrNodePtr constant = apply_user_conversion(lower_expr(case_expr), subj_t, case_expr,
                                                       ConvInit::Copy, &case_expr);
            cmp->children.push_back(promote_integral_if_needed(
                subj_t, decay(std::move(constant), "case constant", case_expr), case_expr));
            mark_constant_evaluated(*cmp->children.back());
            auto ifn = make_node(IrKind::If, *c);
            ifn->children.push_back(std::move(cmp));
            ifn->children.push_back(std::move(jump));
            jump = std::move(ifn);
        }
        out->children.push_back(std::move(jump));
    }
    // No case matched: `default:` if there is one, else past the body.
    out->children.push_back(
        make_goto(default_lbl.empty() ? end_lbl : default_lbl, n));

    // Pass 3 — the body, spliced flat into this Block so the labels
    // are siblings of the gotos above. `break` inside becomes a Goto
    // to `end_lbl` (see `break_ctx_`); `continue` is left alone and
    // propagates out to the enclosing loop.
    break_ctx_.push_back(end_lbl);
    for (std::size_t i = 0; i < body_ast->children.size(); ++i) {
        const Node* c = body_ast->children[i].get();
        if (!c) continue;
        if (c->kind == NodeKind::CaseLabel
            || c->kind == NodeKind::DefaultLabel) {
            out->children.push_back(make_label(labels[i], *c));
            continue;
        }
        append_stmt_flattening_labels(out->children, lower_stmt(*c));
    }
    break_ctx_.pop_back();

    // Pass 3 has walked every statement of this body, so each parked
    // label has either been emitted or belongs to a statement that did
    // not lower; either way nothing outside this switch may see it
    // again (#674). Only THIS switch's own keys are dropped — an
    // enclosing switch may still be walking towards labels it parked
    // before it recursed into us, so a blanket clear() would lose them.
    for (const Node* c : nested) nested_case_labels_.erase(c);

    out->children.push_back(make_label(end_lbl, n));

    scope.close_scope(*out, n);
    current_scope_ = saved_scope;
    return out;
}

// Break / continue / return jump nodes are emitted bare. RAII
// cleanup for any frames they unwind through is handled at
// runtime: each Block on the propagation path runs its own
// `cleanup` before passing the flow status up. The lowerer no
// longer needs to know which frames a jump traverses.
//
// The one exception is a `break` whose nearest enclosing breakable
// construct is a `switch`: that lowers to a plain Block, which has no
// FLoop frame to catch an `IrKind::Break`, so the jump is emitted as
// a Goto to the switch's end label instead ([stmt.break]/1).
IrNodePtr Lowerer::lower_break(const Node& n) {
    if (!break_ctx_.empty() && !break_ctx_.back().empty()) {
        auto out = make_node(IrKind::Goto, n);
        out->label_name = break_ctx_.back();
        return out;
    }
    return make_node(IrKind::Break, n);
}

IrNodePtr Lowerer::lower_continue(const Node& n) {
    // #2834 — the nearest loop is a `for` with a condition declaration,
    // whose `continue` must run the iteration-expression before the
    // round's scope closes (see `continue_ctx_`).
    if (!continue_ctx_.empty() && !continue_ctx_.back().empty()) {
        auto out = make_node(IrKind::Goto, n);
        out->label_name = continue_ctx_.back();
        return out;
    }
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

// See the declaration in lower_internal.h. `c: d: stmt;` parses as
// `LabelStmt(c, LabelStmt(d, stmt))` and used to lower to the same
// nesting, but the interpreter only scans a Block's DIRECT children
// for a Goto's target label — so `goto d` matched nothing, unwound
// past `main` and died with "goto escaped its function". Emit the
// spine flat instead: `Label c` (no body) followed by
// `Label d (stmt)`, both siblings in the enclosing Block. Executing
// a bodiless Label is a no-op, so fall-through semantics are
// unchanged; only the Goto scan sees a difference. #575.
void Lowerer::append_stmt_flattening_labels(std::vector<IrNodePtr>& out,
                                            IrNodePtr stmt) {
    while (stmt && stmt->kind == IrKind::Label
           && stmt->children.size() == 1 && stmt->children[0]
           && stmt->children[0]->kind == IrKind::Label) {
        IrNodePtr inner = std::move(stmt->children[0]);
        stmt->children.clear();
        out.push_back(std::move(stmt));
        stmt = std::move(inner);
    }
    out.push_back(std::move(stmt));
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
        // #1149 — [class.copy.elision]/3's try-block clause is asked of
        // a `throw` operand inside THIS body; a handler's own locals
        // (lowered below, after the pop) answer to the NEXT try out.
        try_body_frames_.push_back(block_locals_.size());
        IrNodePtr body = lower_stmt(*n.children[idx]);
        try_body_frames_.pop_back();
        ++idx;
        // The coroutine-frame locals of the body, ended when an exception
        // leaves it and before a handler is entered (ast.h
        // `ends_spilled_local`).
        if (idx < n.children.size() && n.children[idx]
            && n.children[idx]->kind == NodeKind::Block
            && n.children[idx]->ends_spilled_local) {
            body = guard_with_unwind_cleanup(std::move(body),
                                             lower_stmt(*n.children[idx]), n);
            ++idx;
        }
        out->children.push_back(std::move(body));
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

// [except.handle]/3.3 and /3.4 admit a conversion only for a handler of
// type `cv T` or `const T&`: is the declared type an lvalue reference to
// a pointer or pointer to member that is NOT const-qualified (`B*&`,
// `BP&`, `B* volatile&`, `int S::*&`)? Unknown (an unresolved alias)
// answers false — the permissive old rule.
static bool handler_is_ref_to_nonconst_pointer(const Node* t) {
    t = callable_select::peel_type_alias_node(t);
    if (!t || t->kind != NodeKind::ReferenceType
        || t->punct_id != PunctuatorId::Amp || t->children.empty())
        return false;
    bool is_const = false;
    const Node* r = t->children[0].get();
    for (int hop = 0; r && hop < 64; ++hop) {
        r = callable_select::peel_type_alias_node(r);
        if (!r) return false;
        if (r->kind != NodeKind::QualifiedType) break;
        if (r->keyword_id == KeywordId::Const) is_const = true;
        r = r->children.empty() ? nullptr : r->children[0].get();
    }
    return r && (r->kind == NodeKind::PointerType
                 || r->kind == NodeKind::MemberPointerType) && !is_const;
}

// wave-d10 residue — the pointee cv chain of a POINTER type-id
// (`Type::exc_cv`: two bits per pointee level, level 0 the outermost
// pointee), aliases resolved: `const P*` → const at level 0,
// `const int* const*` → const at 0 and 1. A top-level reference and the
// pointer's own cv are not part of it ([except.handle]/3 ignores them),
// and an array decays to a pointer to its element ([except.throw]/3).
// False when `t` is no object pointer or a level cannot be read: the
// caller then checks nothing. Every name is followed to the class or enum
// it declares, through pinned typedefs and alias-declarations; a name
// pinned to anything else — a template parameter (`using value_type = T`
// read through the primary's declaration, whose argument may be
// `const P`), an alias template, a `decltype`, an unpinned name — hides
// cv this walk cannot see, so it is unreadable, never cv-free.
static bool pointer_cv_chain(const Node* t, std::uint32_t& out) {
    auto peel = [](const Node* n) -> const Node* {
        for (int hop = 0; n && hop < 32; ++hop) {
            if (n->kind != NodeKind::NameRef && n->kind != NodeKind::QualifiedName)
                return n;
            if (n->is_dependent) return nullptr;
            const Declaration* d = n->resolved_decl;
            if (!d && n->kind == NodeKind::QualifiedName && !n->children.empty()
                && n->children.back())
                d = n->children.back()->resolved_decl;
            if (!d || !d->ast_node) return nullptr;
            const Node* ad = d->ast_node;
            if (ad->kind == NodeKind::ClassDecl || ad->kind == NodeKind::EnumDecl)
                return n;
            n = ast_helpers::alias_target_of(*ad);   // null: unreadable
        }
        return nullptr;
    };
    // The object type: no reference, no top-level cv.
    auto qual_bits = [](const Node* q) -> std::uint32_t {
        return q->keyword_id == KeywordId::Const ? 1u
             : q->keyword_id == KeywordId::Volatile ? 2u : 0u;
    };
    // A cv written outside an array (`const A` with `using A = int[2]`)
    // is its element's ([basic.type.qualifier]/3): the decayed pointer
    // points to it.
    std::uint32_t outer = 0;
    for (int hop = 0; hop < 64; ++hop) {
        t = peel(t);
        if (!t) return false;
        if (t->kind == NodeKind::ReferenceType) outer = 0;
        else if (t->kind == NodeKind::QualifiedType) outer |= qual_bits(t);
        else break;
        t = t->children.empty() ? nullptr : t->children[0].get();
    }
    if (!t || (t->kind != NodeKind::PointerType && t->kind != NodeKind::ArrayType)
        || t->children.empty())
        return false;
    std::uint32_t cv = t->kind == NodeKind::ArrayType ? outer : 0;
    const Node* level = t->children[0].get();
    for (unsigned k = 0; level && k < 16; ++k) {
        // A level's cv-qualifiers, also an array's, which are its
        // element's: `const int (*)[3]` points to a const level.
        for (int hop = 0; hop < 64; ++hop) {
            level = peel(level);
            if (!level) return false;
            if (level->kind == NodeKind::ArrayType) {
                level = level->children.empty() ? nullptr : level->children[0].get();
                continue;
            }
            if (level->kind != NodeKind::QualifiedType) break;
            cv |= qual_bits(level) << (2 * k);
            level = level->children.empty() ? nullptr : level->children[0].get();
        }
        if (!level) return false;
        if (level->kind != NodeKind::PointerType) break;
        level = level->children.empty() ? nullptr : level->children[0].get();
    }
    // The pointee must name its type outright: a fundamental type, or a
    // class / enum by a name `peel` stopped at (a template-id may be an
    // alias template's: `add_const_t<P>` is `const P`).
    if (!level || (level->kind != NodeKind::BuiltinType
                   && level->kind != NodeKind::NameRef
                   && level->kind != NodeKind::QualifiedName))
        return false;
    out = cv;
    return true;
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
        // #3159 — [except.handle]/2: a handler of type "array of T" or
        // of function type T is adjusted to "pointer to T", so
        // `catch (int a[10])` catches the `int*` a `throw loc;` throws
        // ([expr.throw]/2) and its variable is that pointer. Matched
        // as the array it was written, it caught nothing (and the
        // unbounded `int a[]` lowered to no type at all). The written
        // declarator is adjusted before lowering; an alias of an array
        // or function type is adjusted on the lowered type.
        if (!pd.children.empty() && pd.children[0]) {
            const Node& tn = *pd.children[0];
            if (tn.kind == NodeKind::ArrayType && !tn.children.empty()
                && tn.children[0]) {
                if (TypePtr elem = lower_type(*tn.children[0]))
                    full_t = module_->types.pointer_to(elem);
            } else {
                full_t = lower_type(tn);
            }
        }
        if (full_t && full_t->kind == TypeKind::Array && full_t->array.elem) {
            full_t = module_->types.pointer_to(full_t->array.elem);
        } else if (full_t && full_t->kind == TypeKind::Function) {
            full_t = module_->types.pointer_to(full_t);
        }
        out->type = unwrap_for_match(full_t);
        out->class_ref = class_of_catch_type(out->type);
        // #2800 — a by-value class handler copy-initialises its
        // variable from an lvalue ([except.handle]/15).
        if (full_t && full_t->kind == TypeKind::Struct && full_t->class_def)
            report_deleted_handler_copy(full_t->class_def, pd);
        // #2300 T7c review r2/r3 — `catch (B*& e)`: a reference to a
        // non-const pointer. The IR carries no const, so the declared
        // type is read from the AST — RESOLVED through type aliases
        // (`using BP = B*; catch (BP& e)` is the same type, and so is
        // `using RR = B*&; catch (RR e)`), never by its spelling.
        if (!pd.children.empty() && pd.children[0]
            && handler_is_ref_to_nonconst_pointer(pd.children[0].get()))
            out->bool_value = true;
        // #2511 — `catch (std::nullptr_t)` matches the thrown `nullptr`'s
        // own record, so it catches a thrown `std::nullptr_t` only, never
        // a thrown `void*` or `int*` ([except.handle]/3). The handler's
        // variable keeps the carrier.
        if (out->type && out->type->kind == TypeKind::Pointer
            && !out->type->member_of && out->type->pointee
            && out->type->pointee->kind == TypeKind::Void
            && !pd.children.empty() && pd.children[0]
            && callable_select::names_nullptr_t(pd.children[0].get()))
            out->type = module_->types.exception_nullptr_t();
        // wave-d10 residue — the handler's pointee cv, which the match
        // checks against the thrown pointer's (`Type::exc_cv`).
        if (out->type && out->type->kind == TypeKind::Pointer
            && !out->type->member_of && !out->type->is_nullptr_t) {
            std::uint32_t cv = 0;
            if (pd.children.empty() || !pd.children[0]
                || !pointer_cv_chain(pd.children[0].get(), cv))
                cv = kExcCvUnknown;
            out->type = module_->types.exception_cv_pointer(out->type, cv);
        }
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
            if (full_t && full_t->kind == TypeKind::Struct && full_t->class_def)
                out->callee = handler_copy_function(full_t->class_def, pd);
            param_decl_map_.emplace(NodeKey{&pd}, v_ptr);
            // #2937 — the handler's scope, as a `block_locals_` depth:
            // its body's frame is pushed at the depth the try-statement
            // was lowered at, after the try body's frame was popped.
            handler_var_depth_[v_ptr] = {block_locals_.size(), &pd};
            handler_params_.insert(v_ptr);   // #2800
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
    // The initializer of an init-statement's declaration is a
    // full-expression ([intro.execution]/5.4): a temporary it creates
    // dies at its end ([class.temporary]/4), before the condition, the
    // body or the iteration expression runs. `lower_stmt`'s VarDecl
    // arm owns that frame (and its reference-extension exception) —
    // calling `lower_var_decl` directly left the temporaries on the
    // caller's Scope frame, alive until the whole if / for ended
    // (#2743). The declared variable itself still goes back to that
    // Scope frame, so its dtor stays at the statement's end.
    if (n.kind == NodeKind::VarDecl) return lower_stmt(n);
    if (n.kind == NodeKind::ExprStmt) return lower_expr_stmt(n);
    // `for (constexpr int k = 2; …)` / `for (static int k = 0; …)` —
    // the decl-specifier keywords fold into a DeclModifierList
    // (#1710); `lower_stmt` owns that wrapper (the static-local
    // promotion and once-guard included), exactly as in a Block.
    if (n.kind == NodeKind::DeclModifierList) return lower_stmt(n);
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
                // Each declarator's initializer is its own
                // full-expression (#2743 — see above).
                block->children.push_back(lower_stmt(*c));
            } else if (c->kind == NodeKind::ExprStmt) {
                block->children.push_back(lower_expr_stmt(*c));
            } else if (c->kind == NodeKind::DeclModifierList
                       || c->kind == NodeKind::StructuredBindingDecl) {
                // A structured binding init-statement (#2720) is
                // wrapped in this Block by the parser; the tuple-like
                // desugaring may already have replaced it by VarDecls.
                block->children.push_back(lower_stmt(*c));
            }
        }
        return block;
    }
    return make_node(IrKind::Block, n);
}

// #959 — `return {…}` whose aggregate has an unfilled member that
// needs a default-constructor call. `lower_class_construct` cannot
// express that in a single `Construct` expression, so build the
// statement form instead: a temporary, the same field-by-field
// sequence the LOCAL spelling emits, and a return of the temporary.
//
//   (ExprBlock (VarDecl __retagg)
//              <emit_class_aggregate_assigns onto VarRef(__retagg)>
//              (VarRef __retagg))
//
// #1050 B8 (d) — the shape used to be a STATEMENT `Block` ending in a
// `Return`, which `lower_return` returned early with: the return object
// was built beside the ownership funnel and the census read the
// `Return`'s operand as a bitwise image of a live object. It is a
// PRVALUE now — an `ExprBlock` that declares its own result slot, which
// is the shape `expr_block_owns_tail` / `prvalue_result_slot` already
// recognise (the converting-ctor and initializer_list builders produce
// it too, #853) — so the caller hands it to the SAME
// `own_into(.., ReturnValue, ElidedInto, cat)` leg every other `return`
// of a class goes through (B4). The funnel then elides it, stamps
// `Variable::owned_by_funnel` and hands `lower_return` the slot for
// `Return::var_ref` (the #460 NRVO stamp the interpreter's return
// unwind reads at `Ctrl::KRet`). Nothing here stamps either mark by
// hand, and `return {…}` stops being a bypass instead of merely
// stopping being counted.
//
// Returns null when there is no enclosing function to hang the local
// off, or when the field walk itself declines — the caller then falls
// back to a named Placeholder rather than to silence.
IrNodePtr Lowerer::build_returned_aggregate(const Node& init_list,
                                            TypePtr ret_t) {
    if (!current_fn_ || !ret_t || ret_t->kind != TypeKind::Struct
        || !ret_t->class_def) {
        return nullptr;
    }
    // `is_temp` because this IS a prvalue's result slot and that flag is
    // what `prvalue_result_slot` keys on — it is how the funnel NAMES
    // the slot it elides. It stays safe against the #630 rule the old
    // `is_temp=false` guarded (a full-expression temp dies at the end of
    // the statement that made it) because `ConsumerOwns` registers the
    // slot with NO frame (`commit_temp`), so no `FullExprFrame` can
    // collect it; the consumer — the return — is its one owner.
    Variable* tmp = mint_temp(
        ret_t, init_list, SlotPolicy::ConsumerOwns,
        TempSpec{"__retagg_", /*numbered=*/true, /*is_temp=*/true});

    auto block = make_node(IrKind::ExprBlock, init_list);
    block->type = ret_t;
    auto vd = make_node(IrKind::VarDecl, init_list);
    vd->var_ref = tmp;
    block->children.push_back(std::move(vd));

    auto base = make_node(IrKind::VarRef, init_list);
    base->var_ref = tmp;
    base->type = ret_t;
    const bool outer_unbuilt = std::exchange(base_elements_unbuilt_, false);
    const bool stored = emit_class_aggregate_assigns(*block, ret_t->class_def, *base, init_list);
    base_elements_unbuilt_ = outer_unbuilt;
    if (!stored) {
        // Leave the half-built block behind rather than the local:
        // the caller emits a Placeholder and nothing reads either.
        return nullptr;
    }
    // The tail is a BARE `VarRef`, not a `to_rvalue` read: that is what
    // `expr_block_owns_tail` matches (a block yielding a temp it
    // declares itself is a prvalue "however lvalue-shaped its tail is"),
    // and reading it out here would classify the block as an
    // `AliasImage` and make the funnel copy the return object.
    auto val = make_node(IrKind::VarRef, init_list);
    val->var_ref = tmp;
    val->type = ret_t;
    block->children.push_back(std::move(val));
    return block;
}

// #1050 B4 — see lower_internal.h. These are the #621 / #653 predicates
// the #469 return leg used to compute inline, kept verbatim: a bare name
// of a by-value parameter or a registered block-local of the class
// itself (an automatic object, [class.copy.elision]/3), or an
// rvalue-reference parameter / automatic local (P1825; `param_is_rvalue_
// ref` is the shared `&&` probe, #466, because the IR collapses `T&` and
// `T&&` into one `Reference`). A reference local never enters
// `block_locals_` (that list tracks objects needing a scope-exit dtor),
// so automatic storage is read off `current_fn_->locals` minus the
// `static` / `thread_local` ones that outlive the frame (#594). A
// `const S&` parameter fails both tests and copies (#469); `const S&&`
// is implicitly movable (an xvalue of `const S`, #2767), and it still
// copies into `S` because `S(S&&)` cannot bind a const rvalue (#648).
static bool variable_is_param_of(const Function& fn, const Variable* v) {
    for (const auto& p : fn.params) {
        if (p.get() == v) return true;
    }
    return false;
}

static bool variable_is_automatic_local_of(const Function& fn,
                                           const Variable* v) {
    if (v->is_static || v->is_thread_local) return false;
    for (const auto& l : fn.locals) {
        if (l.get() == v) return true;
    }
    return false;
}

// #1149 — the ONE extra clause [class.copy.elision]/3 puts on a THROW
// operand that it does not put on a `return` one: the named object's
// scope must not extend beyond the innermost enclosing try-block. A
// local declared INSIDE that try dies on the way out and is movable;
// one declared outside it (`S s; try { throw s; }`) is still live in
// the handler, so it is copied. `try_body_frames_` records the
// `block_locals_` depth each enclosing try's BODY was lowered at, so
// "declared inside it" is "registered in that frame or a deeper one".
bool Lowerer::operand_scope_ends_in_innermost_try(const Variable* v) const {
    if (try_body_frames_.empty()) return true;   // no try — vacuously true
    const std::size_t depth = try_body_frames_.back();
    // #2937 — a handler's parameter is in no `block_locals_` frame (the
    // runtime owns its object), but its scope is the handler's: inside
    // an enclosing try's body when the handler is, outside a try nested
    // in the handler's own body.
    if (is_handler_var(v)) return handler_var_depth_.at(v).first >= depth;
    for (std::size_t i = 0; i < block_locals_.size(); ++i) {
        for (const Variable* w : block_locals_[i]) {
            if (w == v) return i >= depth;
        }
    }
    return false;   // a parameter, or an object of an outer scope
}

// #1050 B4 / #1149 — ONE implicit-move predicate, asked by the two
// consumers [class.copy.elision]/3 names. `throw_scope` adds that
// paragraph's try-block clause; everything else — which names are
// eligible (#621 by-value parameter or block-local of the class,
// #653/P1825 rvalue-reference parameter or automatic local) — is shared
// by construction.
//
// #2767 — the paragraph's cv rule is about VOLATILE only: an implicitly
// movable entity is "a non-volatile object or an rvalue reference to a
// non-volatile object type". A volatile one stays an lvalue in every
// arm (`AsWritten`), its qualifier read through aliases. A CONST one
// qualifies, and its returned name is an xvalue of the CONST type
// (P2266) — `ConstRvalue`, so the one fact this predicate owns (the
// entity's declared cv) travels with the category instead of being
// re-derived from the operand by each consumer. The converting-ctor
// pick reads it as an xvalue whose type is const: a forwarding
// constructor template deduces `U = const C`, `W(const C&&)` beats
// `W(const C&)`, and the [dcl.init.ref]/5 veto refuses `M&&` / `int*&&`
// for it. The funnel's cv-less same-class / slice pick reads it as the
// lvalue probe (#648), so the copy constructor is still what a const
// object selects whatever node reaches the pick (a derived-to-base
// `FieldAccess`, the read through a `const D&&` parameter). Before
// #2767 this predicate answered `AsWritten` for a const name (#1381's
// veto), which made the operand an LVALUE everywhere.
static bool declared_cv(const Variable& v, KeywordId qualifier) {
    return v.ast_back && !v.ast_back->children.empty()
        && value_category::is_cv_qualified_type(
               v.ast_back->children[0].get(), qualifier, {});
}

InitCategory Lowerer::implicit_move_category(const IrNode& expr,
                                             bool throw_scope) const {
    if (!current_fn_ || expr.kind != IrKind::VarRef || !expr.var_ref
        || !expr.var_ref->type) {
        return InitCategory::AsWritten;
    }
    const Variable* v = expr.var_ref;
    if (throw_scope && !operand_scope_ends_in_innermost_try(v)) {
        return InitCategory::AsWritten;
    }
    if (declared_cv(*v, KeywordId::Volatile)) return InitCategory::AsWritten;
    bool movable = false;
    if (v->type->kind == TypeKind::Struct) {
        // #621 — a by-value parameter or a registered block-local of
        // the class itself. #1381's const veto lived here; it is the
        // `ConstRvalue` answer below now.
        // #2937 — or a handler's by-value parameter: an object of
        // automatic storage duration too ([basic.stc.auto]/1, the
        // handler is a block scope), so `catch (M m) { throw m; }` and
        // `return m;` move. Not a registered block-local (the runtime
        // destroys it at the handler's exit), so it never reaches the
        // NRVO arm, which [class.copy.elision]/1.1 denies it anyway.
        movable = variable_is_param_of(*current_fn_, v)
               || is_registered_block_local(v)
               || (is_handler_var(v)
                   && variable_is_automatic_local_of(*current_fn_, v));
    } else if (v->type->kind == TypeKind::Int
               || v->type->kind == TypeKind::Bool
               || v->type->kind == TypeKind::Float
               || v->type->kind == TypeKind::Pointer) {
        // S5 review R2 — a SCALAR object is an implicitly movable entity
        // too ([class.copy.elision]/3: "a non-volatile object or rvalue
        // reference to non-volatile object type" of automatic storage).
        // It only matters where the destination is a CLASS whose
        // converting constructors bind the operand by reference: `R f()
        // { int i = 0; return i; }` with `R(const int&)` + `R(int&&)`
        // takes `R(int&&)` (g++). Before the refbind S5 veto the scorer
        // ranked `int&&` first for every `int`, so the missing category
        // was invisible; with it, the operand read as an lvalue and
        // `R(int&&)` was vetoed.
        movable = variable_is_param_of(*current_fn_, v)
               || variable_is_automatic_local_of(*current_fn_, v);
    } else if (v->type->kind == TypeKind::Reference && v->type->pointee
               && callable_select::param_is_rvalue_ref(*v)) {
        // #653 / #2283 r2 — an rvalue reference to a non-volatile class
        // or SCALAR is an implicitly movable entity as well (P1825 /
        // P2266): `R f(int&& r) { return r; }` binds `R(int&&)`. The arm
        // used to admit a class referent only, so the operand read as an
        // lvalue and `R(int&&)` was vetoed. `declared_cv` peels the
        // reference, so a `const S&&` is a `ConstRvalue` (#648: it still
        // copies into `S`).
        const TypePtr pt = v->type->pointee;
        const bool scalar = pt->kind == TypeKind::Int
            || pt->kind == TypeKind::Bool || pt->kind == TypeKind::Float
            || pt->kind == TypeKind::Pointer;
        movable = (pt->kind == TypeKind::Struct
                   || (scalar && v->ast_back
                       && !v->ast_back->children.empty()))
               && (variable_is_param_of(*current_fn_, v)
                   || variable_is_automatic_local_of(*current_fn_, v));
    }
    if (!movable) return InitCategory::AsWritten;
    return declared_cv(*v, KeywordId::Const) ? InitCategory::ConstRvalue
                                             : InitCategory::Rvalue;
}

// #2420 — does every return statement of `body` (not those of a lambda,
// a local class or a nested function it contains) name the SAME
// declaration, as a possibly parenthesized bare name? Only then may the
// funnel elide a returned local into the caller's result object (NRVO);
// a body that returns two locals, or a local on one path and anything
// else on another, has no single object to build there, so each return
// copy/move-constructs its operand ([class.copy.elision]/3) — the
// constructor C++ runs whenever it does not elide.
bool Lowerer::nrvo_scan(const Node& body) {
    const Declaration* named = nullptr;
    bool ok = true;
    std::vector<const Node*> todo{&body};
    while (ok && !todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (n->kind == NodeKind::LambdaExpr || n->kind == NodeKind::ClassDecl
            || n->kind == NodeKind::FuncDef || n->kind == NodeKind::CtorDef)
            continue;
        if (n->kind == NodeKind::ReturnStmt) {
            const Node* op = n->children.empty() ? nullptr : n->children[0].get();
            while (op && op->kind == NodeKind::ParenExpr && !op->children.empty())
                op = op->children[0].get();
            if (!op) continue;   // `return;`
            if (op->kind != NodeKind::NameRef || !op->resolved_decl
                || (named && named != op->resolved_decl)) {
                ok = false;
                break;
            }
            named = op->resolved_decl;
            continue;
        }
        for (const auto& c : n->children)
            if (c) todo.push_back(c.get());
    }
    return ok;
}

InitCategory Lowerer::return_operand_category(const IrNode& expr) const {
    return implicit_move_category(expr, /*throw_scope=*/false);
}

// #888 — a reference or pointer declared in a template instance and bound to
// a const lvalue: `int& r = p->x;` with `T = const S*`. The semantic pass
// judges the code outside templates; an instance is judged here, by the same
// proof, and reported only when the program uses it. So is `auto* p = x;` with an `x` that is no pointer.
void Lowerer::report_instance_binding(const Node& var) {
    if (var.children.size() < 2 || !var.children[0] || !current_fn_ || !cx_arm_proven_live()
        || (!lowering_template_instance_body() && !origin_unproven(current_fn_))) {
        return;
    }
    const Node* type = var.children[0].get();
    // `T* p;` with `T = int&`.
    if (overload_internal::compound_type_cannot_be_formed(*type, st_, current_scope_)
        && deleted_call_reported_.insert(NodeKey{&var}).second) {
        std::string text;
        report_body_error(var, "the type " + (canonical::spell(*type, text, st_.target_info()) ? "'" + text + "'" : "written here")
                          + " cannot be formed");
        return;
    }
    if (var.children.size() != 3) return;
    std::string refused;
    if (pointer_placeholder_refuses(*type, *var.children[2], st_, current_scope_, &reg_, refused)
        && deleted_call_reported_.insert(NodeKey{&var}).second) {
        report_body_error(*var.children[2], std::move(refused));
        return;
    }
    while (type && type->kind == NodeKind::QualifiedType && !type->children.empty()) {
        type = type->children[0].get();
    }
    if (!type || (type->kind != NodeKind::ReferenceType
                  && type->kind != NodeKind::PointerType)
        || var.children[1]->text.substr(0, 2) == "__") {
        return;
    }
    std::string why;
    const Node* at = instance_binding_error(var, st_, current_scope_, diag_, why);
    if (!at || !deleted_call_reported_.insert(NodeKey{&var}).second) return;
    report_body_error(*at, std::move(why));
}

// An error in the body being lowered. In a template instance, or in a body
// that may come from one (`origin_unproven`: a lambda, a local class, a
// coroutine), it is filed with the function: an instance only a discarded
// statement calls is lowered too, and `drop_unreferenced_instance_bodies`
// removes its error ([temp.inst]/5, [stmt.if]/2).
// Without `needs_use_proof` (the ranker refused every candidate) it goes the
// way every lowering-time error does.
void Lowerer::report_body_error(const Node& at, std::string message,
                                bool needs_use_proof) {
    const DiagnosticLocation loc = diag_loc(at);
    if (!needs_use_proof) {
        report_lowering_error(loc, std::move(message));
        return;
    }
    // An initialiser lowered under its own unit (`UnitScope`) is not the
    // body of `current_fn_`; in an instance nothing proves its use.
    if (!current_fn_ || !unit_override_.is_none()) {
        if (unit_on_use(report_unit())
            || (unit_override_.kind == UnitKey::Kind::Nsdmi
                && origin_unproven(unit_override_.as_class()))) {
            return;
        }
        report_lowering_error(loc, std::move(message));
        return;
    }
    if (!lowering_template_instance_body() && !origin_unproven(current_fn_)) {
        report_lowering_error(loc, std::move(message));
        return;
    }
    Module::UntypedSite s;
    s.line = loc.line;
    s.column = loc.column;
    s.tu_index = loc.tu_index;
    s.fn = current_fn_;
    s.needs_use_proof = true;
    s.text = std::move(message);
    module_->deferred_error_sites.push_back(std::move(s));
}

// #3199 — `T x;` default-initialises `x`: a class with no default
// constructor makes it ill-formed ([dcl.init.general]/7, `N g;` with only
// `N(int)`), and so does a const-qualified type that is not const-default-
// constructible (/8, `const N g;` of an aggregate with an uninitialised
// member). Both refusals are proofs over the class's complete member list.
// `fn` is the function the declaration is in (null for a namespace-scope
// variable or static data member): an instance body the program never uses is
// not judged.
// `const_rule` asks /8, which a defaulted constructor does not satisfy
// either; otherwise /7, asked where no constructor was found to run.
void Lowerer::report_invalid_default_init(const Node& var, TypePtr type,
                                          Function* fn, bool const_rule) {
    if (var.children.size() != 2 || !var.children[0] || !var.children[1]
        || var.children[1]->text.substr(0, 2) == "__") {
        return;
    }
    report_invalid_default_init(var, *var.children[0], type, fn, const_rule);
}

void Lowerer::report_invalid_default_init(const Node& var, const Node& written, TypePtr type,
                                          Function* fn, bool const_rule) {
    while (type && type->kind == TypeKind::Array) type = type->array.elem;
    if (!type || (fn && ((fn->ast_back && tree_has_dependent_name_ref(*fn->ast_back))
                         || !cx_arm_proven_live()))) {
        return;
    }
    const Class* cls = type->kind == TypeKind::Struct ? type->class_def : nullptr;
    if (type->kind == TypeKind::Struct && (!cls || cls->incomplete || class_is_lambda_closure(cls)
                                           || cls->leaf.substr(0, 12) == "__CoroFrame_")) return;
    std::string text;
    const char* const error = semantics::default_initialization_error(written, const_rule, st_, current_scope_);
    const bool deleted = error == semantics::kDeletedDefaultConstructor;
    bool unless_reported = deleted;   // where it is called there may be an error too
    if (cls && !deleted && callable_select::class_lacks_default_ctor(cls)) {
        if (const_rule && !error) return;
        unless_reported = const_rule;
        text = "no matching constructor for default-initialization of '"
            + std::string(cls->name) + "': it has no default constructor";
    } else if (cls && const_rule
               && value_category::is_cv_qualified_type(&written,
                                                       KeywordId::Const, {})
               && callable_select::class_not_const_default_constructible(cls)) {
        text = "default-initialization of an object of const type 'const "
            + std::string(cls->name)
            + "' without a user-provided default constructor";
    } else if (error) {
        text = error;
    } else {
        return;
    }
    if (deleted_call_reported_.count(NodeKey{&var})) return;
    if (!unless_reported) deleted_call_reported_.insert(NodeKey{&var});
    Module::UntypedSite s;
    const DiagnosticLocation loc = diag_loc(var);
    s.line = loc.line;
    s.column = loc.column;
    s.tu_index = loc.tu_index;
    s.fn = fn;
    s.needs_use_proof = true;
    s.unless_reported = unless_reported;
    s.text = std::move(text);
    module_->deferred_error_sites.push_back(std::move(s));
}

// #2636 — P2266 ([expr.prim.id.unqual]/4): the name of an implicitly
// movable entity in a `return` is an XVALUE, and a non-const lvalue
// reference cannot bind one ([dcl.init.ref]/5.4): `int& f(int&& r)
// { return r; }`. A local or by-value parameter returned this way is
// already refused (P2748), so only a reference is judged here, and only where
// the return type is written as such a reference to a type the operand is
// related to — the same class, a base of it, or both not classes — so no
// conversion function can be meant. An instance body the program never uses is not judged
// (`deferred_error_sites`), nor an `if constexpr` arm not proven taken.
void Lowerer::report_move_eligible_lvalue_ref_return(const Node& operand,
                                                     const IrNode& expr) {
    if (!current_fn_ || !current_fn_->return_type || !current_fn_->ret_type_ast
        || current_fn_->return_type->kind != TypeKind::Reference
        || current_fn_->return_type->ref_is_rvalue) {
        return;
    }
    const Node& written = *current_fn_->ret_type_ast;
    if (written.kind != NodeKind::ReferenceType
        || written.punct_id != PunctuatorId::Amp || written.children.empty()
        || !written.children[0] || tree_has_dependent_name_ref(written)) {
        return;
    }
    const Node* referent = written.children[0].get();
    if (value_category::is_cv_qualified_type(referent, KeywordId::Const, {})
        || value_category::is_cv_qualified_type(referent, KeywordId::Volatile, {})
        || (referent->kind == NodeKind::BuiltinType
            && referent->keyword_id == KeywordId::Auto)
        || referent->kind == NodeKind::DecltypeExpr) {
        return;
    }
    const InitCategory cat = return_operand_category(expr);
    if ((cat != InitCategory::Rvalue && cat != InitCategory::ConstRvalue)
        || expr.var_ref->type->kind != TypeKind::Reference) {
        return;
    }
    TypePtr to = current_fn_->return_type->pointee;
    TypePtr from = expr.var_ref->type->pointee;
    if (!to || !from) return;
    if (to->kind == TypeKind::Struct || from->kind == TypeKind::Struct) {
        if (to->kind != from->kind || !to->class_def || !from->class_def
            || (to->class_def != from->class_def
                && !callable_select::class_is_base_of(to->class_def,
                                                      from->class_def))) {
            return;
        }
    }
    if ((current_fn_->ast_back && tree_has_dependent_name_ref(*current_fn_->ast_back))
        || !cx_arm_proven_live()
        || !deleted_call_reported_.insert(NodeKey{&operand}).second) {
        return;
    }
    Module::UntypedSite s;
    const DiagnosticLocation loc = diag_loc(operand);
    s.line = loc.line;
    s.column = loc.column;
    s.tu_index = loc.tu_index;
    s.fn = current_fn_;
    s.needs_use_proof = true;
    s.text = "cannot bind the non-const lvalue reference returned to '"
        + std::string(expr.var_ref->name) + "': the name of an rvalue "
          "reference in a return statement is an xvalue";
    module_->deferred_error_sites.push_back(std::move(s));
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
    // #1050 B7 — the operand is a full-expression of its own (D4): its
    // temporaries die on the way out of THIS statement, in a wrapper
    // block whose cleanup the return unwind runs with the #460 skip for
    // the elided return object. Before B7 they sat in the enclosing
    // block's frame and died there — the same moment, one frame up.
    FullExprFrame frame(*this, FrameKind::FullExpr);
    // #1283 C2 (b) — the `Returns` declaration route. `ret_is_ref`
    // further down reads the bind-vs-copy bit off `return_type`; with
    // C2's honest null a reference return whose pointee did not lower
    // answers "not a reference" and the returned object is COPIED out
    // of a function that promised to hand back a reference to it. The
    // bit comes from the declared return type's AST node instead, and
    // an unlowered reference return refuses here.
    // The check of `validate_placeholders` for a body in a template instance.
    if (std::string why; !n.children.empty() && n.children[0] && current_fn_ && current_fn_->ret_type_ast
        && cx_arm_proven_live() && lowering_template_instance_body()
        && returned_value_refused(*current_fn_->ret_type_ast, *n.children[0], st_, current_scope_, &reg_, why)
        && deleted_call_reported_.insert(NodeKey{n.children[0].get()}).second)
        report_body_error(*n.children[0], std::move(why));
    if (!n.children.empty() && n.children[0] && current_fn_) {
        if (IrNodePtr refusal = refuse_unlowered_reference_type(
                *this, current_fn_->ret_type_ast, current_fn_->return_type,
                n)) {
            out->children.push_back(std::move(refusal));
            return out;
        }
    }
    if (!n.children.empty() && n.children[0]) {
        // Brace-elided return: `return {a, b};` against a function
        // returning a class type T is copy-list-initialisation of T
        // ([stmt.return]/2). The generic InitList lowering can't reach
        // the return type, so route through `lower_class_construct`
        // with the function's class return type.
        //
        // #958 — this used to require `size() >= 2`. A one- or
        // zero-element list fell through to the generic `lower_expr`,
        // which collapses `{i}` to `i` and `{}` to nothing: the
        // function then RETURNED AN INT where its caller expected a
        // struct, and the caller's first field read trapped with
        // "FieldAccess parent is not a struct value" — the very
        // symptom the `<=>` arm below this one exists to prevent, from
        // a different source. `return A{i};` (type named) and
        // `return {i, j};` (two elements) both worked, which is what
        // kept it out of the corpus.
        //
        // The arity was never the discriminator: `lower_class_construct`
        // is the same builder `T t{…}` uses, it already implements
        // [dcl.init.list]/3.2's single-element whole-object case and
        // #882's sole-constructor case, and its own comment lists "a
        // `return {…}`" among the six call sites it was written for.
        TypePtr ret_t = current_fn_ ? current_fn_->return_type : nullptr;
        const Node& operand = *n.children[0];
        IrNodePtr expr;
        if (operand.kind == NodeKind::InitList
            && ret_t && ret_t->kind == TypeKind::Struct
            && ret_t->class_def) {
            if (const char* error = constexpr_if_depth_ == 0 && current_fn_->ret_type_ast
                    ? explicit_list_constructor_error(operand, *current_fn_->ret_type_ast, true,
                                                      st_, current_scope_) : nullptr)
                report_lowering_error(diag_loc(operand), error);
            // #1278 — [stmt.return]/2 + [dcl.init.list]/3: the return
            // object is COPY-LIST-INITIALISED from the list, so when the
            // return type is not an aggregate the list is
            // [over.match.list] constructor selection and nothing else.
            // This route handed it straight to the AGGREGATE builder,
            // which wrote the elements into the fields in declaration
            // order — `U make() { return {3, 4}; }` with `U(int, int)`
            // and `U(double, double)` produced `{3, 4}` where the ctor
            // says `{30, 4}` (clang), and cpplet's own `return
            // {callee.text};` over `vector<string_view>` "built" a
            // one-element vector by writing the view into its first
            // pointer field. #1271 made that write LOUD; the fix is to
            // run the same selector the ARGUMENT spelling `f({3, 4})`
            // has always run — `build_class_init_prvalue`, phase 1 (an
            // `initializer_list` ctor: the shape of all four
            // `vector<string_view>` sites) then phase 2 (every ctor by
            // conversion rank). It yields a prvalue, exactly what the
            // shared tail below elides into the return object through
            // `own_into(.., ReturnValue, ElidedInto, ..)`, and when no
            // constructor claims the list it falls through to the same
            // `lower_class_construct` refusal, so an ill-formed program
            // stays loud.
            // #3034 — and a list an `initializer_list` constructor
            // claims ([over.match.list] phase 1) whatever its elements
            // are: `return {{1, 2}, {3, 4}};` into a class taking
            // `initializer_list<P>` (nested brace elements, which the
            // predicate above exempts) is that constructor's call, as
            // the declaration `T t{{1, 2}, {3, 4}};` already is.
            // A list with a list in it is asked of the constructors as well.
            Class* ret_il_cls = nullptr;
            if ((class_has_declared_ctor(ret_t->class_def) && !operand.children.empty())
                || select_il_ctor(ret_t->class_def, operand,
                                  /*arg_types=*/nullptr, ret_il_cls)) {
                expr = build_class_init_prvalue(operand, operand, ret_t);
            }
            if (!expr) {
                expr = lower_class_construct(operand, ret_t->class_def,
                                             ret_t);
            }
            // #959 — the builder DECLINES (null) when an unfilled slot
            // needs a real default-constructor call: `Construct`'s
            // per-field children cannot express "run this member's
            // ctor", and the backend's `assemble_construct` defaults
            // such a slot with `default_value` instead. Say so rather
            // than returning a null expression, which reaches the
            // caller as a non-struct and trapped with the same
            // "FieldAccess parent is not a struct value" the collapsed
            // form did — indistinguishable from #958 at the trap.
            if (!expr) {
                // #959 — the builder declines when an unfilled slot
                // needs a real default-CONSTRUCTOR call: `Construct`
                // carries one value per field and cannot express "run
                // this member's ctor", and the backend's
                // `assemble_construct` would default that slot with
                // `default_value`, silently skipping a user-provided
                // constructor. Declining was right; producing nothing
                // was not — the null reached the caller as a
                // non-struct and trapped exactly like #958.
                //
                // The LOCAL spelling of the same initialisation
                // (`Res r = {5};`) has always worked, because
                // `emit_class_aggregate_assigns` writes the filled
                // slots and calls `emit_member_ctor_call` for the
                // rest. It takes an arbitrary base lvalue, so a
                // return can use it too: materialise a temporary,
                // run that same statement sequence on it, and return
                // it. No backend change, and the two spellings now
                // lower through one path.
                //
                // #1050 B8 (d) — the builder yields a PRVALUE now, so
                // this falls THROUGH to the shared tail: the ownership
                // funnel (`own_into(.., ReturnValue, ElidedInto, ..)`)
                // elides it into the return object exactly as it does
                // every other class return, and the frame is closed
                // once, by that tail.
                expr = build_returned_aggregate(operand, ret_t);
                if (!expr) {
                    expr = placeholder(operand,
                                       "return {...}: an unfilled aggregate "
                                       "member needs a constructor call");
                }
            }
        } else {
            // #690 — the return type is the [over.over] target, so
            // `return f;` from a fn-pointer-returning function picks
            // the matching overload instead of a Placeholder.
            TargetTypeScope tts(*this, ret_t);
            expr = lower_expr(operand);
        }
        if (expr) report_move_eligible_lvalue_ref_return(operand, *expr);
        // `return s;` takes the local object as an rvalue ([expr.prim.id.unqual]/4): of the conversion
        // functions with a ref-qualifier those apply that take one.
        InitCategory converted_cat = InitCategory::AsWritten;
        if (expr && expr->type) {
            const TypePtr from = expr->type->kind == TypeKind::Reference ? expr->type->pointee : expr->type;
            if (from && from->kind == TypeKind::Struct && from->class_def)
                for (const Function* m : callable_select::conversion_functions_in_hierarchy(from->class_def))
                    if (m->ref_qualifier != Function::RefQualifier::None) converted_cat = return_operand_category(*expr);
        }
        // #790 — `return b;` in a function returning a scalar / pointer
        // when `b` is class-typed is a copy-initialisation of the return
        // value ([stmt.return]/2), so a user conversion operator applies
        // exactly as it does in `int x = b;` and in by-value argument
        // binding. Both of those call `apply_user_conversion`; this
        // site never did, and the class value fell through to the
        // scalar Convert below, which read it as 0. The helper returns
        // `expr` untouched when nothing matches.
        if (ret_t && ret_t->kind != TypeKind::Struct
            && ret_t->kind != TypeKind::Void
            && ret_t->kind != TypeKind::Reference
            && expr && expr->type) {
            TypePtr et = expr->type;
            while (et && et->kind == TypeKind::Reference) et = et->pointee;
            if (et && et->kind == TypeKind::Struct) {
                // #2124 r3 — the WRITTEN return type is the declared
                // destination a conversion template deduces T from.
                expr = apply_user_conversion(
                    std::move(expr), ret_t, operand, ConvInit::Copy,
                    nullptr, current_fn_ ? current_fn_->ret_type_ast
                                         : nullptr, nullptr, converted_cat);
            }
        }
        // #1223 r2 — the CLASS destination of the same copy-
        // initialisation: `W f(const S& s) { return s; }` with
        // `S::operator W()` / `operator const W&()`. The var-decl
        // (`W w = s;`) and by-value argument (`g(s)`) routes run the
        // conversion function first and the converting-ctor route
        // after; this one ran only the ctor route, which declines an
        // unrelated class with no converting ctor, so the source's
        // bitwise image became the return object. Same order here; a
        // reference-returning conversion comes back as the `W` object
        // the funnel copied from the returned glvalue, and the return
        // tail below elides that prvalue into the return object.
        if (ret_t && ret_t->kind == TypeKind::Struct && ret_t->class_def
            && expr && expr->type) {
            TypePtr et = expr->type;
            if (et->kind == TypeKind::Reference) et = et->pointee;
            if (et && et->kind == TypeKind::Struct && et->class_def
                && et->class_def != ret_t->class_def) {
                expr = apply_user_conversion(std::move(expr), ret_t, operand, ConvInit::Copy,
                                             nullptr, nullptr, nullptr, converted_cat);
            }
        }
        // #1635 — the CB-216 arm that used to sit here wrapped an int
        // `return x <=> y;` into the ordering class the function
        // returns: a built-in `<=>` lowered to an int -1 / 0 / 1 then.
        // It now yields the category class itself (lower_operators.cpp,
        // `std_comparison_category_type`), so no int reaches an
        // ordering-class return any more — and one that did would be
        // ill-formed (the classes have no converting constructor from
        // int), so it is no longer wrapped silently.
        // #605 — `return 42;` from a function returning a class type is
        // copy-initialisation of the return object, so the converting
        // ctor must run here. Nothing did: the Return carried the raw
        // int, the caller received a scalar where a struct was promised
        // and died on the first field read ("FieldAccess parent is not
        // a struct value"). Same hole #266/#516 closed at argument
        // sites, so route through the same helper — it already declines
        // the cases that belong elsewhere (same class = copy, a
        // derived source = slicing, a ctor with no runtime body).
        // `bind_reference=false`: a Reference return type never gets a
        // temp minted for it here, that would return a dangling
        // reference rather than fix anything.
        // #1086 — the site node stays `n` (the `return` STATEMENT):
        // every location the selector stamps, and the value category
        // `pass_arg` classifies the operand by, are written against it,
        // and reading the operand's own AST there would make
        // `return t;` from a local a COPY instead of the implicit move
        // (#1006's `return_converting_ctor_family`, leg C). But the
        // #776 ctor-template rescue DEDUCES against a deep copy of the
        // argument AST, and a ReturnStmt node deduces nothing: the
        // rescue never had a candidate to find, so
        // `V pick() { return 5; }` beside `explicit V(int)` +
        // `template<class T> V(const T&)` was REJECTED by the #1062
        // explicit-ctor diagnostic — a rejects-valid clang accepts by
        // picking the template. Worse, the failed rescue also poisoned
        // `ctor_tmpl_conv_misses_` for the (class, argument-type) pair,
        // so a later ARGUMENT site with the same pair inherited the
        // miss. So the operand goes in as `arg_ast`: deduction sees the
        // expression, everything else keeps the statement.
        //
        // #1355 — and the CLASS -> class direction too. #1086 held it
        // back (`operand_is_class ? nullptr : &operand`) because the
        // rescue then reached unconstrained catch-all
        // `template<class U> C(U&&)` ctors whose real-library SFINAE
        // cpplet does not evaluate, and `std::cref(std::cref(x))`
        // (`cb72_cref_of_cref`) crowned `reference_wrapper(U&&)` for
        // what C++ says is a plain COPY: `cref(reference_wrapper<T>)`
        // returns `reference_wrapper<const T>` with T = `const int`,
        // which cpplet spells `reference_wrapper<const const int>` — a
        // DISTINCT `Class*` from the operand's `reference_wrapper<const
        // int>`, because the canonical speller does not collapse
        // duplicate cv-qualifiers. That is EXACTLY the shape #1401's
        // [class.copy.ctor]/5 undo now refuses inside the rescue
        // (lower_call.cpp: a ctor template deduced into the class's own
        // copy / move signature is erased from `cls->methods` again,
        // judged on the instantiated parameter's `Class*` — the case
        // "two distinct `Class*` denote one type"), so the reason for
        // the one-sidedness is gone and the hole it left was the whole
        // of #1355: `std::function<int()> make() { return [k]{…}; }`
        // never ran `function`'s converting ctor TEMPLATE
        // `template<class F> function(F)`, left the closure's bitwise
        // image in the return object, and `make()()` trapped "null
        // pointer deref" on the null `p_` — the RETURN twin of the
        // var-decl leg #1401 fixed one route over. The three legs
        // (call, var-decl, return) now all deduce from the argument
        // EXPRESSION while their own `src` keeps the statement.
        // #1381 — [class.copy.elision]/3 reaches the CONVERTING ctor
        // too. The paragraph's first overload resolution treats the
        // operand as an RVALUE "even if the destination type is
        // different" (P1825), so the category has to travel into the
        // pick here, not only into the funnel below (which sees only
        // the SAME-class copy/move pair). Two sources, both already
        // owned by one place each:
        //
        //   * a NAMED automatic object or by-value parameter —
        //     `return_operand_category`, B4's shared predicate, the
        //     one datum no expression-shape classifier can read;
        //   * anything the syntactic classifier already calls a
        //     non-const prvalue (`return M{…};`, `return f();`) —
        //     `ctor_pick_arg_type`, the #526/#592/#1129 classifier the
        //     var-decl and mem-init routes ask. It answers with a
        //     promoted `Struct&&` for exactly that shape, and keeps
        //     #648's const veto, so a `const M` prvalue stays an
        //     lvalue-ranked operand and copies.
        //
        // Anything else — an lvalue-reference parameter, a conditional,
        // a `static_cast<M&>(x)` — keeps `AsWritten` and copies, which
        // is what [class.copy.elision]/3 says for an object the caller
        // still owns.
        //
        // #2067 round 3 — the first source is asked for EVERY operand
        // type, not only a `Struct`-typed one: an rvalue-REFERENCE
        // variable (`W<B> f(W<D>&& r) { return r; }`, a local `W<D>&&
        // q = …; return q;`) is an implicitly movable entity too
        // (P1825), and its operand is Reference-typed. The gate read
        // `expr->type->kind == Struct`, so `return_operand_category`'s
        // own rvalue-reference arm was never asked, the operand reached
        // the ctor-template selector as a plain NAME — an lvalue — and
        // its `W(W<U>&&)` was refused (a silent bitwise image). The
        // reader decides which names qualify (a `const S&&` or an
        // lvalue-reference parameter still copies); this site only
        // hands it the operand.
        InitCategory conv_cat = InitCategory::AsWritten;
        if (ret_t && expr && expr->type) {
            conv_cat = return_operand_category(*expr);
            if (conv_cat == InitCategory::AsWritten
                && expr->type->kind == TypeKind::Struct) {
                TypePtr promoted =
                    ctor_pick_arg_type(operand, expr->type,
                                       member_proof_of(expr.get(), operand));
                if (promoted && promoted->kind == TypeKind::Reference
                    && promoted->ref_is_rvalue) {
                    conv_cat = InitCategory::Rvalue;
                }
            }
        }
        if (ret_t && expr) {
            maybe_convert_arg_via_ctor(expr, ret_t, n,
                                       /*bind_reference=*/false,
                                       /*allow_class_arg=*/true,
                                       ConvInit::Copy,
                                       &operand,
                                       conv_cat);
            // #2283 — still the raw operand where a class object belongs:
            // ill-formed when no converting constructor can take it.
            // #2800 — an object of ANOTHER class too (the reader proves
            // the classes unrelated): `return m;` of a `const M` local
            // against `Box(M&&)` alone, whose xvalue of `const M` the
            // pick above refused.
            TypePtr left_t = expr && expr->type ? expr->type : nullptr;
            if (left_t && left_t->kind == TypeKind::Reference)
                left_t = left_t->pointee;
            if (expr && ret_t->kind == TypeKind::Struct && ret_t->class_def
                && left_t
                && (left_t->kind != TypeKind::Struct
                    || (left_t->class_def
                        && left_t->class_def != ret_t->class_def))) {
                report_no_viable_copy_init(ret_t->class_def, *expr, operand,
                                           conv_cat, n);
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
            // Whether a local's / parameter's DECLARED type is a
            // reference. The written `&` (under any cv) answers on the
            // AST face; a reference spelled through an alias
            // (`using ref = G&; ref sr(ref x) { return x; }`, a class
            // template's `typedef T& ref;`) only in the type the
            // spelling names ([dcl.typedef]/2), so the lowered type is
            // asked too — the check may only fire on a PROVEN
            // by-value object, never on a spelling it cannot read.
            auto declared_reference = [&](const Node& tn) {
                if (tn.kind == NodeKind::ReferenceType
                    || (tn.kind == NodeKind::QualifiedType
                        && !tn.children.empty() && tn.children[0]
                        && tn.children[0]->kind == NodeKind::ReferenceType))
                    return true;
                TypePtr lt = lower_type(tn);
                return !lt || lt->kind == TypeKind::Reference;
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
                        const bool is_ref_typed =
                            declared_reference(*vast->children[0]);
                        // `static`/`thread_local` locals outlive the
                        // frame — exempt them (#594).
                        if (fn_local && !is_ref_typed
                            && !expr_ast->resolved_decl->is_static_local) {
                            is_local_value = true;
                        }
                    } else if (vast->kind == NodeKind::ParamDecl
                                && !vast->children.empty()
                                && vast->children[0]) {
                        // Value-by-value parameters are local to
                        // the callee — returning a reference to
                        // them dangles after the frame pops.
                        // Reference parameters are caller-owned.
                        const bool is_ref_typed =
                            declared_reference(*vast->children[0]);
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
            report_invalid_base_conversion(operand, expr->type, ret_t);
            out->children.push_back(bind_ref(std::move(expr), ret_t, n,
                                             RefBind::Initialise,
                                             current_fn_ ? current_fn_->ret_type_ast : nullptr,
                                             ConvInit::Copy, &operand));
        } else {
            // C5 of #1051 — EVERY class-aware leg of this by-value
            // return path is gated on `ret_t && ret_t->kind ==
            // TypeKind::Struct`: the #475 slice below, the #460 NRVO
            // stamp, the `Construct` and #1011 ExprBlock temp stamps,
            // the #1000 conditional elision and the #469 copy-ctor
            // leg. So a NULL `ret_t` does not mean "a scalar is being
            // returned" — it means the function's return type never
            // lowered, and all seven guards decline at once. The
            // operand then falls through to `to_rvalue` at the tail
            // of this branch, which hands the caller a BITWISE IMAGE
            // of a class object while the source keeps its scope-exit
            // destructor: the caller's copy and the callee's local
            // own the same buffers, and #451 makes the second free
            // real.
            //
            // Armed on the `ClassAnswer::Yes` half ONLY, the rule
            // files 1 and 2 of this step settled on: we refuse only
            // when the operand is a KNOWN class being sent down the
            // scalar/bitwise arm. An operand that is itself untyped
            // (`ClassAnswer::Unknown`) is producer debt — #997 /
            // #1032 — and refusing it here would trap programs that
            // are correct today; that half stays folded, and the
            // census keeps counting it in the `return` row.
            //
            // A KNOWN scalar return type is not this guard's business
            // (`require_typed` answers null for any usable type), and
            // a reference return took the branch above.
            if (expr
                && class_of_operand(*expr).answer == ClassAnswer::Yes) {
                IrNodePtr ret_probe = make_node(IrKind::Return, n);
                ret_probe->type = ret_t;
                if (IrNodePtr ph = require_typed(*this, *ret_probe,
                                            TypePos::ReturnValue,
                                            "return object of ",
                                            class_of_operand(*expr).cls,
                                            n)) {
                    out->children.push_back(std::move(ph));
                    return frame.close_around(wrap_return_with_post_checks(std::move(out), n), n);
                }
            }
            // #1050 B4 — the return object goes through THE funnel.
            // What used to be this file's own D2 table — the #475
            // slice, the #460 NRVO stamp, the `Construct` and #1011
            // ExprBlock stamps, the #1000 conditional elision and the
            // #469 copy leg with its #621/#653 implicit-move predicates
            // and raw `__retcpy_` mint — is one `own_into` under
            // `ConsumerKind::ReturnValue` / `SlotPolicy::ElidedInto`:
            // the funnel slices, elides a prvalue's result slot or an
            // NRVO local, or copy/move-constructs a fresh unregistered
            // slot, and hands the slot back for THIS statement to adopt
            // as its return object — `Return::var_ref`, the stamp the
            // interpreter skips on the return unwind, so the one object
            // is never destroyed as the callee's local AND handed to
            // the caller. The one datum the funnel cannot read off the
            // operand is [class.copy.elision]/3 — whether a bare NAME
            // is implicitly movable — computed once here
            // (`return_operand_category`) and PASSED IN, never
            // re-derived inside the funnel. An xvalue operand
            // (`std::move(s)`, `static_cast<S&&>(s)`, a `T&&`-returning
            // call) needs no rule: the funnel's own classifier reads it
            // off the operand AST, #648's const rvalue included.
            //
            // A DECLINED value (a class not passed by address, or an
            // object of some other class the conversion attempt above
            // left as it was) goes on to the tail below exactly as
            // before; a REFUSED one is the loud form (#1019: a class
            // whose copy/move constructor cannot run is a Placeholder
            // now, where it used to be a bitwise image whose buffers the
            // callee's local then freed).
            //
            // Entered on the `ClassAnswer::Yes` half ONLY — the rule C5
            // file 3 settled for this position: an operand that is
            // itself untyped (a conditional one of whose arms is a
            // Placeholder, an `auto` local nothing resolved) is
            // producer debt, and refusing the WHOLE return for it would
            // trap the typed arm a program takes today
            // (`conditional_arm_sibling_typed`). Such an operand keeps
            // the tail below, the arm-level Placeholder it may carry,
            // and its row in the `CPPLET_DBG_UNTYPED` census. Nothing
            // is lost on that half: the NRVO stamp needs a REGISTERED
            // local, and a local whose type never lowered was never
            // registered.
            if (expr && ret_t && ret_t->kind == TypeKind::Struct
                && ret_t->class_def
                && class_of_operand(*expr).answer == ClassAnswer::Yes) {
                const InitCategory cat = return_operand_category(*expr);
                OwnedValue owned =
                    own_return_object(std::move(expr), ret_t, operand, cat);
                switch (owned.decision()) {
                    case OwnDecision::Refused:
                        out->children.push_back(owned.release());
                        return frame.close_around(wrap_return_with_post_checks(std::move(out), n), n);
                    case OwnDecision::Elided:
                        // The slot IS the return object: skip its
                        // cleanup on this unwind path (a prvalue's
                        // registered temp, or the NRVO local — which
                        // other return paths of the same function still
                        // destroy normally).
                        if (owned.slot()) out->var_ref = owned.slot();
                        expr = owned.release();
                        break;
                    case OwnDecision::Constructed:
                        // A fresh, UNREGISTERED slot (`ElidedInto` mints
                        // without a cleanup entry): the value form is
                        // `ExprBlock{ ExprStmt(Construct); read(slot) }`,
                        // and the read is what the caller receives.
                        // #1941 — the slot IS the return object here
                        // too, so it carries the same stamp an elided
                        // one does: the interpreter's return unwind
                        // RELOCATES the object out of the stamped slot
                        // instead of handing the caller a COPY of it
                        // (a class pointing into its own storage,
                        // `self = &buf`, kept pointing at the callee's
                        // dead slot). No cleanup entry
                        // names the slot, so the skip half is moot.
                        if (owned.slot()) out->var_ref = owned.slot();
                        expr = owned.as_value(*this, n);
                        break;
                    case OwnDecision::Declined:
                        expr = owned.release();
                        break;
                }
            }
            IrNodePtr rv = to_rvalue(std::move(expr));
            // #765 — last-resort read-through for a BY-VALUE return
            // whose operand still lowered to a reference bind. The
            // canonical source is a cast to a reference type:
            // `auto f() { return static_cast<int&>(g); }` deduces
            // `int` (plain `auto` decays, correctly) while the operand
            // lowers to `AddrOf(GlobalRef g)` typed `Reference(int)`.
            // `to_rvalue` does not catch that shape — it reads through
            // lvalue KINDS and reference-returning CALLS, and an
            // `AddrOf` is neither — so the raw `Value*` was handed out
            // where an `int` was promised and the caller read the
            // address bits as the value (the `4574227800` in the
            // issue). Reference RETURN types are unaffected: they take
            // the `bind_ref` branch above and never reach here.
            //
            // Matched on the reference-BIND shapes (`is_ref_bind_shape`
            // above), not merely on "the type is a Reference". Two
            // earlier, broader spellings of this guard both regressed,
            // and each names a real hazard:
            //
            //   * "any reference-typed node" fires on a reference-typed
            //     `BinaryOp` (`std::plus<T>::operator()` and friends),
            //     whose IR is not a place at all — the interpreter died
            //     with "lvalue kind not yet supported: BinaryOp"
            //     (tests/std/functional/typed_functor.in), 14 unit
            //     tests with it.
            //   * "anything `to_rvalue` returned unchanged" fires a
            //     SECOND time on `to_rvalue`'s own wrap, which keeps
            //     the OPERAND's reference type — so every `return f();`
            //     of a `T&`/`T&&`-returning `f` got double-dereferenced.
            //
            // Deliberately scoped to non-array returns on top of that.
            // An array return (`static_cast<A3&>(arr)` behind `auto`,
            // which cpplet does not decay yet) has no meaningful
            // read-through at all, so the net must not have an opinion
            // about a shape it does not model.
            //
            // #1007 — STRUCT returns used to be excluded too, on the
            // reasoning that the copy-ctor / NRVO / slicing machinery
            // above owns how a class value leaves the frame. It owns
            // the decision, but not every outcome: when
            // `pick_constructor` finds nothing callable (`cc == nullptr`
            // — a declared-only copy/move ctor, e.g. #1007's out-of-line
            // move ctor that never reached the instance), the struct
            // return falls through to HERE with a bare
            // `AddrOf` typed `Reference(Struct)` and the function then
            // returned a raw ADDRESS where a struct value was promised.
            // The caller read the pointer bits as the object and trapped
            // at its first field ("FieldAccess parent is not a struct
            // value"), or segfaulted on Linux. Extending the net does
            // NOT second-guess that machinery: `is_ref_bind_shape`
            // deliberately does not match the `ExprBlock{Construct;
            // &tmp}` form every legitimate class temp takes (see its
            // comment), so the only struct shape that can reach the
            // read-through is the pathological bare bind. A bitwise
            // image is still not a copy — the operand's ownership is
            // not transferred — but it is a value of the promised
            // TYPE, which the address never was.
            //
            // The read-through is typed with the REFERENT's type, not
            // `ret_t`. Typing it `ret_t` made the node lie about its
            // payload and — because `promote_integral_if_needed` below
            // compares `expr->type` against `ret_t` — silently
            // suppressed the conversion it exists to insert: CB-37's
            // `bool b = 5;` hazard, reached as
            // `bool f() { return static_cast<int&>(gi); }` returning
            // the raw 300 instead of `true`. With the referent's type
            // the next line emits the `Convert` by itself, exactly as
            // for any other by-value return.
            if (rv && ret_t
                && is_ref_bind_shape(rv.get())
                && rv->type->pointee
                && ret_t->kind != TypeKind::Reference
                && ret_t->kind != TypeKind::Array) {
                auto rd = make_node(IrKind::LValueToRValue, n);
                rd->type = rv->type->pointee;
                rd->children.push_back(std::move(rv));
                rv = std::move(rd);
            }
            rv = promote_integral_if_needed(ret_t, std::move(rv), n);
            out->children.push_back(std::move(rv));
        }
    }
    return frame.close_around(wrap_return_with_post_checks(std::move(out), n), n);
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

namespace {

// Did the source spell a destructor WITH A BODY for this class
// itself? An implicit dtor's `ast_back` is the ClassDecl, so the node
// kind separates the two.
//
// `~C() = default;` is spelled but does nothing of its own
// ([class.dtor]/8: it is trivial unless a base or member makes it
// non-trivial), so it is NOT a reason on its own — the base/member
// walk in `class_needs_dtor_call` below still answers for those.
// std/chrono's `duration` is the worked example: `~duration() =
// default;` over a single `long long` used to read as "needs
// destruction", which made every by-value `duration` parameter an
// object passed by address whose copy constructor (`duration(const
// duration&) = default;`) has no runtime body — an unconstructible
// combination that has no honest lowering (#965 review).
bool class_has_user_dtor(const Class* c) {
    for (const Function* m : c->methods) {
        if (!m || !m->is_destructor || m->owning_class != c) continue;
        const Node* a = m->ast_back;
        if (!a || a->is_defaulted) continue;
        if (a->kind == NodeKind::DtorDef
            || a->kind == NodeKind::DtorDecl
            || a->kind == NodeKind::OutOfLineDtorDef) {
            return true;
        }
    }
    return false;
}

// Does destroying a `c` object run anything at all? Every class gets
// an implicit dtor synthesized, and its body stays EMPTY until
// `append_member_destruction_to_dtors` fills it in — which happens
// after body lowering, i.e. after this question is asked. So
// `find_dtor(c) != nullptr` says nothing, and the subobject graph has
// to be inspected directly. Only used to decide whether unrolling one
// dtor call per array element is worth the IR: a false positive costs
// N empty calls, never correctness.
bool class_needs_dtor_call(const Class* c, int depth = 0) {
    if (!c) return false;
    if (depth > 8) return true;               // give up conservatively
    if (class_has_user_dtor(c)) return true;
    if (!c->virtual_subobjects.empty()) return true;
    for (const Class* b : c->bases) {
        if (class_needs_dtor_call(b, depth + 1)) return true;
    }
    for (const Field& f : c->fields) {
        TypePtr t = f.type;
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        if (t && t->kind == TypeKind::Struct && t->class_def
            && class_needs_dtor_call(t->class_def, depth + 1)) {
            return true;
        }
    }
    return false;
}

}  // namespace

// D2 (docs/design/by-value-param-ownership.md) — the exported face of
// the two file-local predicates above, for `class_passed_by_address`
// (lower_byval.cpp): does destroying a `c` object run anything?
bool Lowerer::class_needs_destruction(const Class* c) {
    return class_needs_dtor_call(c);
}

// D2 — is copying or moving a `c` object more than a bitwise copy?
// [class.copy.ctor]/11 in the terms this IR has: a copy/move ctor
// SPELLED with a body (not `= default`, whose triviality is its
// members'), a virtual function or virtual base, or a base / member
// class for which the same is true. A class whose every copy and move
// ctor is deleted is also "non-trivial for the purposes of calls"
// (Itanium §3.1.1): it can only ever be passed as a prvalue, and that
// prvalue's object is the parameter — which is exactly what passing
// by address expresses.
bool Lowerer::class_has_nontrivial_copy_or_move(const Class* c, int depth) {
    if (!c) return false;
    if (depth > 8) return true;               // give up conservatively
    // #2300 T7d-2a — [class.copy.ctor]/11: a DYNAMIC class's copy and
    // move are never trivial (they write the vptrs), and the lowerer now
    // synthesizes them as real constructors for every dynamic class, so
    // passing one by value constructs a parameter object through them.
    if (class_declares_dynamic(c)) return true;
    bool any_copy_or_move = false;
    bool all_deleted = true;
    for (const Function* m : c->methods) {
        // [class.copy.ctor]: an instantiated constructor template is
        // never a copy/move special member, even when its substituted
        // parameter is V& or V&&. Materializing one must not change
        // the calling convention or trivial-copy status of V.
        if (!m || !callable_select::is_copy_or_move_ctor(*m, c)) continue;
        any_copy_or_move = true;
        const Node* a = m->ast_back;
        if (!a) continue;                     // synthesized: memberwise
        if (a->is_deleted) continue;
        all_deleted = false;
        if (a->is_defaulted) continue;        // trivial iff members are
        // User-provided ([dcl.fct.def.default]/5): spelled in the class
        // with a body, or declared there and defined out of line (the
        // #928 shape keeps `ast_back` on the in-class `CtorDecl`).
        if (a->kind == NodeKind::CtorDef || a->kind == NodeKind::CtorDecl) {
            return true;
        }
    }
    if (any_copy_or_move && all_deleted) {
        // Only user-spelled `= delete`s count: a class with NO
        // copy/move ctor at all is handled by the synthesized ones.
        bool spelled = false;
        for (const Function* m : c->methods) {
            if (m && m->owning_class == c && m->is_constructor
                && m->ast_back && m->ast_back->is_deleted) {
                spelled = true;
                break;
            }
        }
        if (spelled) return true;
    }
    for (const Class* b : c->bases) {
        if (class_has_nontrivial_copy_or_move(b, depth + 1)) return true;
    }
    for (const Field& f : c->fields) {
        TypePtr t = f.type;
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        if (!t || t->kind != TypeKind::Struct || !t->class_def || t->class_def == c) continue;
        if (class_has_nontrivial_copy_or_move(t->class_def, depth + 1)
            // #2963: a template moves the member (a base is a field as well).
            || is_moved_by_template(c, f)) {
            return true;
        }
    }
    return false;
}

bool Lowerer::array_element_needs_dtor_call(TypePtr arr_type) {
    TypePtr elem = arr_type;
    while (elem && elem->kind == TypeKind::Array) elem = elem->array.elem;
    if (!elem || elem->kind != TypeKind::Struct || !elem->class_def) {
        return false;
    }
    if (!find_dtor(elem->class_def)) return false;
    return class_needs_dtor_call(elem->class_def);
}

// #787 — does this array's innermost element class apply its own
// default member initialisers, or those of its members, through its
// constructors? Same question `Class::nsdmi_ctor_owned` answers for a
// scalar slot, asked through however many array dimensions. An aggregate
// element type has the eager pass fill what a brace list leaves out
// (`A a[2] = {{1}}`) unless a constructor of its own applies it.
bool Lowerer::array_elem_nsdmi_ctor_owned(TypePtr arr_type) {
    TypePtr elem = arr_type;
    while (elem && elem->kind == TypeKind::Array) elem = elem->array.elem;
    const Class* k = elem && elem->kind == TypeKind::Struct ? elem->class_def : nullptr;
    return k
        && (k->nsdmi_ctor_owned
            || (k->aggregate_verdict > static_cast<signed char>(semantics::AggregateVerdict::Aggregate)
                && member_ctor_owns_nsdmi(k)));
}

// Number of innermost elements an array type covers, i.e. the length
// of the flat index space `emit_array_default_ctors` /
// `emit_array_dtor_calls` walk in lockstep (#696).
std::size_t Lowerer::array_flat_len(TypePtr t) {
    std::size_t n = 1;
    while (t && t->kind == TypeKind::Array) {
        n *= t->array.size;
        t = t->array.elem;
    }
    return n;
}

Variable* Lowerer::array_lvalue_owner(const IrNode& base_lvalue) {
    const IrNode* cur = &base_lvalue;
    while (cur && cur->kind != IrKind::VarRef) {
        if (cur->children.empty() || !cur->children[0]) return nullptr;
        cur = cur->children[0].get();
    }
    if (!cur || !cur->var_ref || !cur->var_ref->type) return nullptr;
    // Only an array-typed LOCAL is tracked: a member array's chain
    // bottoms out in `this`, which owns no scope-exit cleanup.
    if (cur->var_ref->type->kind != TypeKind::Array) return nullptr;
    return cur->var_ref;
}

// #705 — recover the FLAT element index a constant `Subscript` chain
// (`Subscript(Subscript(VarRef(arr), i), j)`) addresses, in the same
// linear space `emit_array_default_ctors` / `emit_array_dtor_calls`
// walk, so an explicit-element ctor statement can stamp its slot.
// False when any index is non-constant or the chain does not bottom
// out in a VarRef.
bool Lowerer::array_lvalue_flat_index(const IrNode& lvalue,
                                      std::size_t& out) {
    std::size_t linear = 0;
    const IrNode* cur = &lvalue;
    while (cur && cur->kind == IrKind::Subscript) {
        if (cur->children.size() < 2 || !cur->children[0]
            || !cur->children[1]
            || cur->children[1]->kind != IrKind::IntConst
            || cur->children[1]->int_value < 0) {
            return false;
        }
        linear += static_cast<std::size_t>(cur->children[1]->int_value)
                  * array_flat_len(cur->type);
        cur = cur->children[0].get();
    }
    if (!cur || cur->kind != IrKind::VarRef) return false;
    out = linear;
    return true;
}

void Lowerer::mark_ctor_progress(IrNode& stmt, Variable* owner,
                                 std::size_t index) {
    if (!owner) return;
    stmt.ctor_progress_var = owner;
    stmt.ctor_progress_index = static_cast<int>(index);
    stmt.ctor_progress_guard = false;
    ctor_progress_slots_.insert({owner, index});
}

void Lowerer::guard_ctor_progress(IrNode& stmt, Variable* owner,
                                  std::size_t index) {
    if (!owner) return;
    // A block-scope `static` / `thread_local` is destroyed at program
    // exit from `module_->static_local_dtors`, outside any activation
    // that could hold its progress mark — and its "was it ever
    // constructed?" question is already answered by the #640/#651
    // once-guard variable carried alongside that entry.
    if (owner->is_static || owner->is_thread_local) return;
    if (!ctor_progress_slots_.count({owner, index})) return;
    stmt.ctor_progress_var = owner;
    stmt.ctor_progress_index = static_cast<int>(index);
    stmt.ctor_progress_guard = true;
}

// #1184 — is `n` a route that FILLS slot `v` which the interpreter does
// NOT arm? A `VarDecl` naming the slot, and a direct constructor `Call`
// whose `this` is `&v` (the shape the class-init builders emit when they
// initialise a slot in place rather than through a `Construct`). Finding
// one is why the guard is refused: an unarmed route would leave a real
// object undestroyed, which is a worse defect than the one being fixed.
static bool unstampable_fill_of(const IrNode& n, const Variable* v) {
    if (n.kind == IrKind::VarDecl && n.var_ref == v) return true;
    if (n.kind != IrKind::Call || !n.callee || !n.callee->is_constructor
        || n.children.empty() || !n.children[0]) {
        return false;
    }
    const IrNode& self = *n.children[0];
    if (self.kind != IrKind::UnaryOp || self.un_op != UnOp::AddrOf
        || self.children.empty() || !self.children[0]) {
        return false;
    }
    const IrNode& target = *self.children[0];
    return target.kind == IrKind::VarRef && target.var_ref == v;
}

// The statement that builds slot `v` in place inside an expression, the
// shape of a converted argument: `ExprBlock{ VarDecl v; v.T(args); … }`.
// The declaration names the storage; the object exists when the statement
// is done.
static IrNode* in_place_ctor_statement(IrNode& block, const Variable* v) {
    if (block.kind != IrKind::ExprBlock || block.children.size() < 2) return nullptr;
    const IrNode* decl = block.children[0].get();
    IrNode* stmt = block.children[1].get();
    if (!decl || decl->kind != IrKind::VarDecl || decl->var_ref != v
        || (!decl->children.empty() && decl->children[0])
        || !stmt || stmt->kind != IrKind::ExprStmt || stmt->children.size() != 1
        || !stmt->children[0] || stmt->children[0]->kind != IrKind::Call
        || !unstampable_fill_of(*stmt->children[0], v)) {
        return nullptr;
    }
    return stmt;
}

// The conditional every arm of which builds slot `v`, in the block that
// declares it (`Lowerer::yield_conditional_slot`): the object exists when the
// arm that runs has built it, never at the declaration.
static IrNode* conditional_into_declared_slot(IrNode& block, const Variable* v) {
    if (block.kind != IrKind::ExprBlock || block.children.size() != 3) return nullptr;
    const IrNode* decl = block.children[0].get();
    IrNode* stmt = block.children[1].get();
    if (!decl || decl->kind != IrKind::VarDecl || decl->var_ref != v || !decl->bare_storage
        || !stmt || stmt->kind != IrKind::ExprStmt || stmt->children.size() != 1
        || !stmt->children[0]
        || prvalue_behind_commas(*stmt->children[0]).kind != IrKind::Ternary)
        return nullptr;
    return stmt->children[0].get();
}

// #1184 — see lower_internal.h. The walk stays inside the
// full-expression's own tree: `cleanup` lists hold destruction, never
// construction, and a nested frame that already closed carries its own
// temps' `Construct` nodes in `children`, which is where they belong.
void Lowerer::note_ctor_built_temp(IrNode& root, Variable* v) {
    IrNode* one[1] = {&root};
    note_ctor_built_temps(one, one + 1, v);
}

void Lowerer::note_ctor_built_temps(IrNode* const* first, IrNode* const* last,
                                    Variable* v) {
    if (!v) return;
    std::vector<IrNode*> fills;
    bool unstampable = false;
    // The two routes that FILL a full-expression slot, and the two the
    // interpreter arms: a `Construct` that CALLS a constructor into the
    // slot (armed when the ctor RETURNS — an exception out of it never
    // reaches that continuation) and a `Materialize` (armed by its
    // store). Stamping the fill node itself is what keeps the arming
    // free on every untracked slot, and is the same
    // `mark_ctor_progress` contract a statement-level ctor call uses.
    // EVERY fill site is collected, never just the first: a mixed
    // conditional (#1000) reaches ONE slot through a `Construct` in one
    // arm and a `Materialize` in the other, and an arm left unstamped
    // would leave the slot unarmed and leak.
    auto walk = [&](auto&& self, IrNode& n) -> void {
        if (IrNode* built = in_place_ctor_statement(n, v)) {
            fills.push_back(built);
            return;
        }
        if (IrNode* cond = conditional_into_declared_slot(n, v)) return self(self, *cond);
        if (unstampable_fill_of(n, v)) { unstampable = true; return; }
        if (n.var_ref == v
            && (construct_calls_ctor(n) || n.kind == IrKind::Materialize)) {
            fills.push_back(&n);
            return;
        }
        for (const auto& c : n.children) if (c) self(self, *c);
    };
    for (IrNode* const* it = first; it != last; ++it) {
        if (*it) walk(walk, **it);
    }
    // One-sided by construction: the guard goes on only when EVERY
    // route that fills this slot is one the interpreter arms.
    // A fill node that already carries somebody else's stamp cannot take
    // this one, so it could never arm the slot: veto rather than guard a
    // dtor one of its fills would never reach.
    for (IrNode* n : fills) {
        if (n->ctor_progress_var && n->ctor_progress_var != v) return;
    }
    if (unstampable || fills.empty()) return;
    for (IrNode* n : fills) mark_ctor_progress(*n, v, 0);
}

// #1050 B7 / #1184 — THE closer: the ONE place a closed
// `FullExprFrame`'s temporaries turn into destructor calls. Routing
// every frame-closing site through it is what keeps the "constructed"
// stamping and the dtor emission from drifting apart — the first cut of
// #1184 instrumented only the three `lower_byval.cpp` closers, and the
// two that built their own (`lower_condition`, the for-increment) went
// on destroying never-constructed temporaries in `if (use(T(9)))`,
// `while`, `do..while`, a `for` condition and `for (;; use(T(9)))`.
// `temps` is consumed in the order given (callers hand it over already
// reversed when they want destruction order); `roots` is the
// full-expression the frame closed around, scanned for each temp's
// construction. `kept` receives the temps that really got a dtor.
//
// The temporaries of a full-expression end in the reverse order of the completion
// of their construction ([class.temporary]), which is not always
// that of their registration: a braced argument is built for the parameter of the
// constructor that the other arguments select, a new-placement after the
// initializer. The full-expression itself says it.
std::vector<IrNodePtr> Lowerer::emit_frame_temp_dtors(
        const std::vector<Variable*>& registered,
        IrNode* const* roots_first, IrNode* const* roots_last,
        const Node& src, std::vector<Variable*>* kept) {
    std::vector<IrNodePtr> dtors;
    std::vector<Variable*> temps = registered;
    if (temps.size() > 1 && std::all_of(temps.begin(), temps.end(), [](const Variable* v) {
            return v && v->is_temp && !v->lives_with_declaration; })) {
        const auto place = ir::reverse_order_of_completion(roots_first, roots_last);
        std::vector<Variable*> built;
        for (Variable* v : temps) if (place.count(v)) built.push_back(v);
        std::stable_sort(built.begin(), built.end(), [&](const Variable* a, const Variable* b) {
            return place.at(a) < place.at(b); });
        auto next = built.begin();
        for (Variable*& v : temps) if (place.count(v)) v = *next++;
    }
    // The partly built arrays, each behind the last of its elements'
    // temporaries; of two at one place the later begun ends first.
    std::vector<std::pair<const Variable*, IrNodePtr>> partly;
    for (std::size_t i = 0; i < temps.size(); ++i) {
        Variable* v = temps[i];
        if (roots_first != roots_last) {
            note_ctor_built_temps(roots_first, roots_last, v);
        }
        IrNodePtr d = emit_local_dtor_call(v, src);
        if (d && kept) kept->push_back(v);
        const auto made = list_element_temps_.find(v);
        if (d && made != list_element_temps_.end()) {
            const Variable* last = nullptr;
            for (std::size_t k = i + 1; k < temps.size(); ++k)
                if (std::find(made->second.begin(), made->second.end(), temps[k]) != made->second.end()
                    && emit_local_dtor_call(temps[k], src))
                    last = temps[k];
            // (those of a declaration that keeps the array end with it, in a scope of their own)
            const bool elsewhere = std::any_of(made->second.begin(), made->second.end(), [&](Variable* t) {
                return (v->lives_with_declaration || t->discarded_operand_temp)
                    && std::find(temps.begin(), temps.end(), t) == temps.end() && emit_local_dtor_call(t, src);
            });
            if ((last || elsewhere) && mark_whole_array(roots_first, roots_last, v)) {
                partly.emplace_back(last ? last : v, std::move(d));
                d = make_node(IrKind::Block, src);
                auto base = make_node(IrKind::VarRef, src);
                base->var_ref = v;
                base->type = v->type;
                emit_array_dtor_calls(*d, *base, v->type, src, v, array_flat_len(v->type));
            }
        }
        if (d) dtors.push_back(std::move(d));
        for (std::size_t k = partly.size(); k-- > 0;) {
            if (partly[k].first != v) continue;
            dtors.push_back(std::move(partly[k].second));
            partly.erase(partly.begin() + static_cast<std::ptrdiff_t>(k));
        }
    }
    return dtors;
}

// The array `v` of a list ends at two places: let the statement that completes
// its last element say that it is whole (`IrNode::ctor_progress_whole`). False
// when an element is built without a mark, or in static storage, where no
// activation keeps marks.
bool Lowerer::mark_whole_array(IrNode* const* roots_first, IrNode* const* roots_last, const Variable* v) {
    const std::size_t n = array_flat_len(v->type);
    if (n == 0 || v->is_static || v->is_thread_local) return false;
    for (std::size_t k = 0; k < n; ++k)
        if (!ctor_progress_slots_.count({v, k})) return false;
    std::vector<IrNode*> work(roots_first, roots_last);
    bool found = false;
    while (!work.empty()) {
        IrNode* at = work.back();
        work.pop_back();
        if (!at) continue;
        if (at->ctor_progress_var == v && !at->ctor_progress_guard
            && at->ctor_progress_index == static_cast<int>(n) - 1) {
            at->ctor_progress_whole = static_cast<int>(n);
            found = true;
        }
        for (const auto& c : at->children) work.push_back(c.get());
    }
    if (found)
        for (std::size_t k = 0; k < n; ++k) ctor_progress_slots_.insert({v, n + k});
    return found;
}

void Lowerer::emit_array_dtor_calls(IrNode& seq, const IrNode& base_lvalue,
                                    TypePtr arr_type, const Node& src,
                                    Variable* owner,
                                    std::size_t linear_base) {
    TypePtr elem = arr_type->array.elem;
    if (!elem) return;
    const std::size_t stride = array_flat_len(elem);
    for (std::size_t k = arr_type->array.size; k-- > 0;) {
        auto subscript = make_node(IrKind::Subscript, src);
        subscript->type = elem;
        subscript->children.push_back(clone_lvalue_ir(base_lvalue, src));
        auto idx = make_node(IrKind::IntConst, src);
        idx->int_value = static_cast<std::int64_t>(k);
        idx->type = module_->types.int_t(::target::IntKind::Int);
        subscript->children.push_back(std::move(idx));
        if (elem->kind == TypeKind::Array) {
            emit_array_dtor_calls(seq, *subscript, elem, src, owner,
                                  linear_base + k * stride);
            continue;
        }
        Function* dtor = find_dtor(elem->class_def);
        if (!dtor) continue;
        const IrNode& slot = *subscript;
        auto fresh = [&]() { return clone_lvalue_ir(slot, src); };
        if (auto d = build_complete_destruction(elem->class_def, elem,
                                                 dtor, fresh, src)) {
            // [except.ctor]/2 (#696) — this slot is destroyed only if
            // its element ctor ran to completion.
            guard_ctor_progress(*d, owner, linear_base + k);
            seq.children.push_back(std::move(d));
        }
    }
}

IrNodePtr Lowerer::guard_with_unwind_cleanup(IrNodePtr guarded, IrNodePtr cleanup,
                                             const Node& src) {
    auto landing = make_node(IrKind::Catch, src);
    landing->int_value = kUnwindCleanupCatch;
    landing->children.push_back(std::move(cleanup));
    auto out = make_node(IrKind::Try, src);
    out->children.push_back(std::move(guarded));
    out->children.push_back(std::move(landing));
    return out;
}

// Build the complete destruction sequence for a class-typed
// local. The local is the most-derived object of its scope, so
// after `Call(~T)` we emit one `Call(~V)` per virtual base
// subobject in reverse construction order. Returns null when
// the local has no resolvable dtor — implicit-dtor synthesis
// populates one for every class, so a null here points at a
// synthesis miss.
IrNodePtr Lowerer::emit_local_dtor_call(Variable* local, const Node& src) {
    if (!local || !local->type) return nullptr;
    // An array-of-class local destroys element-wise, last slot first
    // ([stmt.dcl]/3 — the elements are subobjects with the same
    // storage duration as the array) (#629).
    if (local->type->kind == TypeKind::Array) {
        if (!array_element_needs_dtor_call(local->type)) return nullptr;
        auto base = make_node(IrKind::VarRef, src);
        base->var_ref = local;
        base->type = local->type;
        auto seq = make_node(IrKind::Block, src);
        emit_array_dtor_calls(*seq, *base, local->type, src, local, 0);
        if (seq->children.empty()) return nullptr;
        return seq;
    }
    if (local->type->kind != TypeKind::Struct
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
    auto d = build_complete_destruction(
        cls, local->type, dtor, fresh_local_lvalue, src);
    // [except.ctor]/2 (#696) — a local whose constructor threw is not
    // destroyed. Only locals that got a real ctor call are tracked.
    if (d) guard_ctor_progress(*d, local, 0);
    return d;
}

// The declared object of a lowered declaration: the first non-temp
// `VarDecl` in it, in emission order. Temps around it belong to the
// initialiser's full-expression and are `is_temp`.
//
// #929 — this used to peek exactly one Block level down, which is
// where the object sits for `static S s(3);`. An initialiser that
// materialises a CLASS temporary (`static S s(1, E{2});`, and every
// `static std::vector<int> v(3, 7);` — the allocator argument alone
// is one) adds a scope for that temp's cleanup, so the object's
// `VarDecl` sits one Block FURTHER down. The one-level scan found
// nothing, `wrap_static_local_once` returned the declaration
// UNGUARDED, and the consequences compounded: the constructor re-ran
// on every call, the object never got static storage, and an escaping
// address (`return &s;` / `return s;` from a `const T&` accessor —
// the `keyword_table()` idiom) then read a cell that had gone away.
// The visible symptom was a trap far from here, on the first field
// read through the returned reference.
//
// Only Blocks are descended, so this still cannot reach a `VarDecl`
// belonging to any other statement.
static Variable* declared_object_of(const IrNode& node) {
    if (node.kind == IrKind::VarDecl) {
        return (node.var_ref && !node.var_ref->is_temp) ? node.var_ref
                                                        : nullptr;
    }
    if (node.kind != IrKind::Block) return nullptr;
    for (const auto& c : node.children) {
        if (!c) continue;
        if (Variable* v = declared_object_of(*c)) return v;
    }
    return nullptr;
}

// #2175 — the `VarDecl` of `obj`, through Blocks only, the same
// descent as `declared_object_of`.
static const IrNode* declaration_of(const IrNode& node, const Variable* obj) {
    if (node.kind == IrKind::VarDecl)
        return node.var_ref == obj ? &node : nullptr;
    if (node.kind != IrKind::Block) return nullptr;
    for (const auto& c : node.children) {
        if (!c) continue;
        if (const IrNode* d = declaration_of(*c, obj)) return d;
    }
    return nullptr;
}

// The object an `ExprBlock` declares itself and yields, when that is no
// temporary slot (`std::initializer_list<E>{a, b}` over its array).
static const Variable* block_own_object(const IrNode& block) {
    const IrNode* obj = block.children.empty() ? nullptr
                                               : block.children.back().get();
    if (obj && obj->kind == IrKind::UnaryOp && obj->un_op == UnOp::AddrOf
        && !obj->children.empty())
        obj = obj->children[0].get();
    if (!obj || obj->kind != IrKind::VarRef || !obj->var_ref
        || obj->var_ref->is_temp)
        return nullptr;
    for (const auto& c : block.children)
        if (c && c->kind == IrKind::VarDecl && c->var_ref == obj->var_ref)
            return obj->var_ref;
    return nullptr;
}

// [class.temporary]/6: a member access extends the object it is applied to
// only through a member of non-reference type. `R{S(1)}.r` with
// `struct R { const S& r; };` is an object of its own.
static bool is_reference_member(const IrNode& access) {
    const Class* c = access.class_ref;
    return c && access.field_index < c->fields.size() && c->fields[access.field_index].type
        && c->fields[access.field_index].type->kind == TypeKind::Reference;
}

// #2175 — the temporaries a reference initialiser BINDS
// ([class.temporary]/6): walk the operand positions through which the
// reference reaches an object — the bound glvalue itself, a member
// subobject of it, both arms of a conditional, the tail of a comma
// (an `ExprBlock`'s value) — and collect the temporary slot found
// there. Any other node ends the walk without an answer, so a class
// temporary this cannot place keeps its end-of-initialiser
// destruction (one-sided).
static void collect_ref_bound_temps(const IrNode* e,
                                    std::vector<Variable*>& out) {
    while (e) {
        switch (e->kind) {
            case IrKind::Materialize:
            case IrKind::VarRef:
                if (e->var_ref && e->var_ref->is_temp) out.push_back(e->var_ref);
                return;
            case IrKind::UnaryOp:
                if (e->un_op != UnOp::AddrOf || e->children.empty()) return;
                e = e->children[0].get();
                break;
            case IrKind::FieldAccess:
                if (e->children.empty() || is_reference_member(*e)) return;
                e = e->children[0].get();
                break;
            case IrKind::ExprBlock:
                if (e->children.empty()) return;
                if (const Variable* il = block_own_object(*e);
                    il && callable_select::is_initializer_list_type(il->type)) {
                    // `const auto& r = std::initializer_list<E>{a, b};`: the
                    // list's array lives as long ([dcl.init.list]/6).
                    for (const auto& c : e->children)
                        if (c && c->kind == IrKind::VarDecl && c->var_ref
                            && c->var_ref->is_temp && c->var_ref->type
                            && c->var_ref->type->kind == TypeKind::Array)
                            out.push_back(c->var_ref);
                    return;
                }
                e = e->children.back().get();
                break;
            case IrKind::Ternary:
                if (e->children.size() < 3) return;
                collect_ref_bound_temps(e->children[1].get(), out);
                e = e->children[2].get();
                break;
            default:
                return;
        }
    }
}

// #3141 — see lower_internal.h. `proven_bound_temps` answers false when
// some path ends at a node it cannot place.
static bool not_an_object(TypePtr t) {
    // A scalar / pointer / void value: the reference (if it binds it at
    // all) binds an implicit temporary with nothing to destroy.
    return t && t->kind != TypeKind::Struct && t->kind != TypeKind::Array
        && t->kind != TypeKind::Reference;
}

// The array of the `std::initializer_list` that `block` builds from `{…}`:
// a temporary the block declares ([dcl.init.list]/6). False when there is none,
// unless the list is an empty one, built by its default constructor.
static bool list_arrays_of(const IrNode& block, std::vector<Variable*>& out) {
    bool found = block.children.size() == 2 && block.children[0]
        && block.children[0]->kind == IrKind::ExprStmt && !block.children[0]->children.empty()
        && block.children[0]->children[0]
        && block.children[0]->children[0]->kind == IrKind::Construct
        && block.children[0]->children[0]->callee
        && result_lend::construct_arg_count(*block.children[0]->children[0]) == 0;
    for (const auto& c : block.children)
        if (c && c->kind == IrKind::VarDecl && c->var_ref && c->var_ref->is_temp && c->var_ref->type
            && c->var_ref->type->kind == TypeKind::Array) {
            out.push_back(c->var_ref);
            found = true;
        }
    return found;
}

static bool proven_bound_temps(const IrNode* e, std::vector<Variable*>& out,
                               int depth = 0) {
    if (!e || depth > 64) return false;
    switch (e->kind) {
        case IrKind::Materialize:
        case IrKind::VarRef:
            if (!e->var_ref) return false;
            if (e->var_ref->is_temp) out.push_back(e->var_ref);
            return true;
        case IrKind::GlobalRef:
            return true;
        case IrKind::UnaryOp:
            if ((e->un_op == UnOp::AddrOf || e->un_op == UnOp::Deref)
                && !e->children.empty()) {
                return proven_bound_temps(e->children[0].get(), out, depth + 1);
            }
            return not_an_object(e->type);
        case IrKind::FieldAccess:
            if (is_reference_member(*e)) return true;
            [[fallthrough]];
        case IrKind::Subscript:
        case IrKind::MemberPtrAccess:
        case IrKind::DynCast:
            if (e->children.empty()) return false;
            return proven_bound_temps(e->children[0].get(), out, depth + 1);
        case IrKind::ExprBlock: {
            if (e->children.empty()) return false;
            // What the object refers to lives as long as it does.
            if (const Variable* own = block_own_object(*e))
                return callable_select::is_initializer_list_type(own->type)
                    && list_arrays_of(*e, out);
            return proven_bound_temps(e->children.back().get(), out, depth + 1);
        }
        case IrKind::Ternary:
            if (e->children.size() < 3) return false;
            return proven_bound_temps(e->children[1].get(), out, depth + 1)
                && proven_bound_temps(e->children[2].get(), out, depth + 1);
        case IrKind::Convert:
            if (e->type && (e->type->kind == TypeKind::Reference
                            || e->type->kind == TypeKind::Pointer)) {
                if (e->children.empty()) return false;
                return proven_bound_temps(e->children[0].get(), out, depth + 1);
            }
            return not_an_object(e->type);
        case IrKind::Call:
        case IrKind::VirtualCall:
            // A reference or pointer result names an object the callee
            // chose — never one this full-expression's binding extends
            // ([class.temporary]/6.9: a temporary bound to a reference
            // parameter ends with the full-expression). A class prvalue
            // result is not a slot this walk can place.
            return e->type
                && (e->type->kind == TypeKind::Reference
                    || not_an_object(e->type));
        default:
            return not_an_object(e->type);
    }
}

// #3141 r2 — the temporaries whose STORAGE may flow into a value: the
// bound temporary's own initialiser is not always the object the
// reference sees. The IR builds a conditional's class arm in a slot of
// its own and the `Materialize` copies it bitwise (`b ? S(&x) : throw
// 1`), and a copy the IR does not elide (`S(S(&x))`, `S(make(&x))`)
// constructs the bound slot from a second temporary. Every temporary a
// value is read from, or a constructor argument reaches by address, is
// therefore treated as bound too (an OVER-approximation keeps a
// temporary alive to block exit, the previous rule; only an operand
// whose value is computed — an arithmetic operation, a call's result —
// cuts the flow). False when a class-typed node is not placed.
static bool constructs_from_another_object(const IrNode& construct);
// A member or an element, read as the value of a new object: a copy of it
// (`RR{…}.a`), so that nothing the enclosing temporary binds is extended. Not
// for a class with a destructor, whose copy is a constructor call; one that is
// read bit by bit shares what it owns with the source.
static bool copies_subobject(const IrNode& e) {
    if (e.kind != IrKind::FieldAccess && e.kind != IrKind::Subscript) return false;
    const TypePtr t = e.type && e.type->kind == TypeKind::Reference ? e.type->pointee : e.type;
    return t && t->kind == TypeKind::Struct && t->class_def && !class_needs_dtor_call(t->class_def);
}
static bool value_source_temps(const IrNode* e, std::vector<Variable*>& out,
                               int depth = 0) {
    if (!e) return true;
    if (depth > 64) return false;
    switch (e->kind) {
        case IrKind::VarRef:
        case IrKind::Materialize:
            if (!e->var_ref) return false;
            if (e->var_ref->is_temp) out.push_back(e->var_ref);
            return true;
        case IrKind::GlobalRef:
        case IrKind::Throw:
            return true;
        case IrKind::LValueToRValue:
            if (not_an_object(e->type)) return true;   // a value read from it
            if (e->children.empty()) return false;
            return copies_subobject(*e->children[0])
                || value_source_temps(e->children[0].get(), out, depth + 1);
        case IrKind::FieldAccess:
        case IrKind::Subscript:
        case IrKind::MemberPtrAccess:
        case IrKind::DynCast:
        case IrKind::Convert:
            if (e->children.empty()) return false;
            return value_source_temps(e->children[0].get(), out, depth + 1);
        case IrKind::UnaryOp:
            if (e->un_op == UnOp::AddrOf || e->un_op == UnOp::Deref) {
                if (e->children.empty()) return false;
                return value_source_temps(e->children[0].get(), out, depth + 1);
            }
            return not_an_object(e->type);
        case IrKind::ExprBlock:
            if (e->children.empty()) return false;
            return value_source_temps(e->children.back().get(), out, depth + 1);
        case IrKind::Ternary:
            if (e->children.size() < 3) return false;
            return value_source_temps(e->children[1].get(), out, depth + 1)
                && value_source_temps(e->children[2].get(), out, depth + 1);
        case IrKind::Construct:
            if (e->var_ref && e->var_ref->is_temp) out.push_back(e->var_ref);
            if (constructs_from_another_object(*e)) return true;
            for (std::size_t k = 0; k < result_lend::construct_arg_count(*e); ++k) {
                const IrNode* c = result_lend::construct_arg(*e, k);
                // What a reference member is bound to is no part of the object.
                if (c && !e->callee && c->type && c->type->kind == TypeKind::Reference) continue;
                if (!value_source_temps(c, out, depth + 1)) return false;
            }
            return true;
        case IrKind::Call:
        case IrKind::VirtualCall:
            // A fresh result; its arguments are separate objects.
            return true;
        default:
            return not_an_object(e->type);
    }
}

// A constructor whose first parameter is not an object of its own class
// (`X(const D&)`, `X(int, D)`) builds the slot from its arguments, never
// out of their storage: the temporaries among them are bound to its
// parameters and end with the full-expression ([class.temporary]/6.9). A
// copy or move constructor's source may be the object the source program
// has only one of, a copy the IR did not elide, which matters where that object
// holds a binding: what it is bound to lives on with the copy. Not a source of a
// derived class (`B(D(3))`) or a member or an element (`B(W{…}.b)`), which is an
// object of its own ([dcl.init.general]/16.6.1).
static bool is_constructor_call(const IrNode& n) {
    return n.kind == IrKind::Call && n.callee && n.callee->is_constructor && !n.children.empty();
}
static bool constructs_from_another_object(const IrNode& construct) {
    const bool call = is_constructor_call(construct);
    const Function* f = call || construct.kind == IrKind::Construct ? construct.callee : nullptr;
    if (!f || f->params.size() < 2 || !f->params[1]) return false;
    TypePtr p = f->params[1]->type;
    if (p && p->kind == TypeKind::Reference) p = p->pointee;
    if (!p) return false;
    if (p->kind != TypeKind::Struct
        || (p->class_def && f->owning_class && p->class_def != f->owning_class)
        || !type_may_hold_binding(p))
        return true;
    const IrNode* arg = !call ? result_lend::construct_arg(construct, 0)
                              : construct.children.size() > 1 ? construct.children[1].get() : nullptr;
    while (arg && !arg->children.empty()
           && (arg->kind == IrKind::ExprBlock || arg->kind == IrKind::LValueToRValue
               || arg->kind == IrKind::Convert
               || (arg->kind == IrKind::UnaryOp && arg->un_op == UnOp::AddrOf)))
        arg = arg->children.back().get();
    if (arg && (arg->kind == IrKind::FieldAccess || arg->kind == IrKind::Subscript)) return true;
    const Variable* source = arg && (arg->kind == IrKind::VarRef || arg->kind == IrKind::Materialize)
                                 ? arg->var_ref : nullptr;
    return source && source->type && source->type->kind == TypeKind::Struct
        && source->type->class_def && f->owning_class && source->type->class_def != f->owning_class;
}

static const IrNode* member_place_root(const IrNode* e);

// #3141 r2 — every node of `init` that WRITES a temporary: its
// construction, a constructor called on it, its `Materialize`, a declaration of it, or an
// assignment to it or to a member / element of it.
static void collect_temp_writers(
        const IrNode& n,
        std::vector<std::pair<const Variable*, const IrNode*>>& out) {
    if (n.var_ref && n.var_ref->is_temp
        && (n.kind == IrKind::Construct || n.kind == IrKind::Materialize
            || n.kind == IrKind::VarDecl)) {
        out.emplace_back(n.var_ref, &n);
    }
    if (is_constructor_call(n) && n.children[0] && n.children[0]->kind == IrKind::UnaryOp
        && n.children[0]->un_op == UnOp::AddrOf && !n.children[0]->children.empty()) {
        const IrNode* object = n.children[0]->children[0].get();
        if (object && object->kind == IrKind::VarRef && object->var_ref && object->var_ref->is_temp)
            out.emplace_back(object->var_ref, &n);
    }
    if (n.kind == IrKind::Assign && !n.children.empty() && n.children[0]) {
        const IrNode* root = member_place_root(n.children[0].get());
        if (root && root->kind == IrKind::VarRef && root->var_ref
            && root->var_ref->is_temp)
            out.emplace_back(root->var_ref, &n);
    }
    for (const auto& c : n.children)
        if (c) collect_temp_writers(*c, out);
}

// #3141 — may an object of type `t` hold a binding [class.temporary]/6
// extends along with it: a reference (member), an `initializer_list`
// (its backing array, [dcl.init.list]/6), or anything unknown.
bool type_may_hold_binding(TypePtr t, int depth) {
    if (!t || depth > 8) return true;
    switch (t->kind) {
        case TypeKind::Reference:
            return true;
        case TypeKind::Array:
            return type_may_hold_binding(t->array.elem, depth + 1);
        case TypeKind::Struct: {
            const Class* c = t->class_def;
            if (!c || callable_select::is_initializer_list_type(t)) return true;
            for (const auto& f : c->fields)
                if (type_may_hold_binding(f.type, depth + 1)) return true;
            for (const Class* b : c->bases) {
                if (!b) return true;
                for (const auto& f : b->fields)
                    if (type_may_hold_binding(f.type, depth + 1)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

std::vector<Variable*> reference_bound_temps(const IrNode* init) {
    std::vector<Variable*> out;
    collect_ref_bound_temps(init, out);
    return out;
}

static void collect_arm_member_owners(const IrNode* e, bool in_arm,
                                      std::vector<Variable*>& out) {
    if (!e) return;
    if (in_arm && e->kind == IrKind::FieldAccess)
        collect_ref_bound_temps(e, out);
    for (std::size_t i = 0; i < e->children.size(); ++i)
        collect_arm_member_owners(e->children[i].get(),
                                  in_arm || (e->kind == IrKind::Ternary && i > 0),
                                  out);
}

// Contract in lower_internal.h.
std::vector<Variable*> conditional_member_owners(const IrNode* init) {
    const std::vector<Variable*> bound = reference_bound_temps(init);
    std::vector<Variable*> read, out;
    collect_arm_member_owners(init, false, read);
    for (Variable* v : read)
        if (std::find(bound.begin(), bound.end(), v) == bound.end())
            out.push_back(v);
    return out;
}

// [class.temporary]/6, [dcl.init.list]/6: the temporaries that live as long as
// an object initialised with `value`, because a reference member of an aggregate
// or an `initializer_list` in it is bound to them. What a constructor or a
// function binds ends with the full-expression. The slots of temporaries the
// object is made of are added too: their own initialisers say what they hold.
// False when a part of `value` cannot be placed.
static bool proven_held_temps(const IrNode* value, std::vector<Variable*>& out, int depth = 0);
static bool proven_element_temps(const IrNode* e, TypePtr t, std::vector<Variable*>& out, int depth) {
    if (!t) return false;
    if (t->kind == TypeKind::Reference) return proven_bound_temps(e, out, depth + 1);
    return !type_may_hold_binding(t) || proven_held_temps(e, out, depth + 1);
}

static bool proven_held_temps(const IrNode* value, std::vector<Variable*>& out, int depth) {
    if (!value) return true;
    if (depth > 64) return false;
    switch (value->kind) {
        case IrKind::Call:
        case IrKind::VirtualCall:
        case IrKind::Throw:
            return true;
        case IrKind::VarRef:
            if (!value->var_ref) return false;
            if (value->var_ref->is_temp) out.push_back(value->var_ref);
            return true;
        case IrKind::Materialize:
        case IrKind::VarDecl:
        case IrKind::LValueToRValue:
            if (value->children.empty()) return value->kind == IrKind::VarDecl;
            if (value->kind == IrKind::LValueToRValue && copies_subobject(*value->children[0])) return true;
            return value->children.size() == 1
                && proven_held_temps(value->children[0].get(), out, depth + 1);
        case IrKind::ExprBlock:
            if (value->children.empty()) return false;
            if (callable_select::is_initializer_list_type(value->type)) return list_arrays_of(*value, out);
            return !block_own_object(*value)
                && proven_held_temps(value->children.back().get(), out, depth + 1);
        case IrKind::Ternary:
            return value->children.size() == 3
                && proven_held_temps(value->children[1].get(), out, depth + 1)
                && proven_held_temps(value->children[2].get(), out, depth + 1);
        case IrKind::Construct: {
            if (value->callee) return true;
            const std::vector<int> slots = result_lend::aggregate_child_slots(*value);
            const bool array = !value->class_ref && value->type && value->type->kind == TypeKind::Array;
            if (!value->class_ref && !array) return false;
            for (std::size_t k = 0; k < result_lend::construct_arg_count(*value); ++k) {
                const IrNode* ch = result_lend::construct_arg(*value, k);
                if (!ch) continue;   // its default member initializer: ends with the initialisation
                TypePtr t = array ? value->type->array.elem : nullptr;
                if (!array && k < slots.size() && slots[k] >= 0
                    && static_cast<std::size_t>(slots[k]) < value->class_ref->fields.size())
                    t = value->class_ref->fields[static_cast<std::size_t>(slots[k])].type;
                if (!proven_element_temps(ch, t, out, depth + 1)) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

bool mark_temps_the_reference_does_not_bind(const IrNode* init,
                                            const std::vector<Variable*>& frame) {
    std::vector<Variable*> bound;
    if (!init || !proven_bound_temps(init, bound)) return false;
    // r2 — close over the bound temporaries' writers: whatever a writer
    // stores into a bound slot may share its storage, and what it binds to
    // a reference in the slot lives as long.
    std::vector<std::pair<const Variable*, const IrNode*>> writers;
    collect_temp_writers(*init, writers);
    for (std::size_t i = 0; i < bound.size(); ++i) {
        const Variable* t = bound[i];
        const bool holds = type_may_hold_binding(t->type);
        bool written = false;
        for (const auto& [v, w] : writers) {
            if (v != t) continue;
            written = true;
            std::vector<Variable*> more;
            bool ok = true;
            if (w->kind == IrKind::Assign) {
                ok = w->children.size() >= 2
                    && value_source_temps(w->children[1].get(), more);
                if (ok && holds)
                    ok = proven_element_temps(w->children[1].get(), w->children[0]->type, more, 0);
            } else if (!copies_other_temporary(*w)) {
                if (!constructs_from_another_object(*w))
                    for (const auto& c : w->children)
                        if (!value_source_temps(c.get(), more)) ok = false;
                if (ok && holds) ok = proven_held_temps(w, more);
            }
            if (!ok) return false;
            for (Variable* m : more)
                if (std::find(bound.begin(), bound.end(), m) == bound.end())
                    bound.push_back(m);
        }
        if (holds && !written) return false;
    }
    for (Variable* v : frame) {
        if (!v || !v->is_temp || v->lives_with_declaration) continue;
        if (!v->bound_in_parens && std::find(bound.begin(), bound.end(), v) != bound.end()) continue;
        v->discarded_operand_temp = true;
    }
    return true;
}

// #2504 — [class.temporary]/6: a temporary bound to a reference MEMBER
// by the aggregate initialization of a declared object from a BRACED
// list (`A a{T(40), 2};`, `A a = {T(40), 2};`, nested braces and array
// elements included) persists as long as that object. The declaration
// lowers to the object's `VarDecl` of an aggregate `Construct` (#2431;
// `mark_aggregate_element_temps`) or, where that builder declines, to the
// `VarDecl` plus one `Assign` per member; for a
// reference member rooted at the declared object (through member /
// element places), the temporaries its initializer binds
// (`collect_ref_bound_temps`) get `lives_with_declaration`, so the
// full-expression frame hands them to the enclosing scope instead of
// destroying them at the end of the declaration (a static local's
// promotion then carries them along, `wrap_static_local_once`). `A a =
// A{…};` initialises `a` itself, so it extends them too, as in g++ (clang++
// 18 ends them with the full-expression). Not extended: a parenthesised
// aggregate initialization ([class.temporary]/6.10, `bound_in_parens`), a
// new-expression and a mem-initializer (neither is a declaration
// statement; the latter is ill-formed, [class.base.init]/11).
static const IrNode* member_place_root(const IrNode* e) {
    while (e && (e->kind == IrKind::FieldAccess || e->kind == IrKind::Subscript)
           && !e->children.empty())
        e = e->children[0].get();
    return e;
}

// #2431 — the same, for the declaration's aggregate `Construct` (`VarDecl
// a (Construct A …)`, the prvalue route `build_declared_aggregate_init`
// lends `a` to): a child stored into a REFERENCE member binds the
// temporaries `collect_ref_bound_temps` finds; a child that is itself an
// aggregate `Construct` (a nested braced element, an array element) is
// part of the same object, so its reference members are walked too. A
// child with a constructor (`callee`) is a separate initialization whose
// temporaries end with the full-expression, as in clang.
static void mark_list_array(const IrNode* e, std::vector<Variable*>& marked);
static void mark_element_temps(const IrNode* ch, TypePtr ft, const Variable* obj,
                               std::vector<Variable*>& marked);

static void mark_aggregate_element_temps(const IrNode* e, const Variable* obj,
                                         std::vector<Variable*>& marked) {
    if (!e || e->kind != IrKind::Construct || e->callee) return;
    const std::vector<int> slots = result_lend::aggregate_child_slots(*e);
    for (std::size_t k = 0; k < slots.size(); ++k) {
        const IrNode* ch = result_lend::construct_arg(*e, k);
        if (slots[k] < 0 || !ch) continue;
        TypePtr ft = nullptr;
        if (e->class_ref) {
            const std::size_t i = static_cast<std::size_t>(slots[k]);
            if (i < e->class_ref->fields.size()) ft = e->class_ref->fields[i].type;
        } else if (e->type && e->type->kind == TypeKind::Array) {
            ft = e->type->array.elem;
        }
        mark_element_temps(ch, ft, obj, marked);
    }
}

static void mark_member_assignment(const IrNode& a, const Variable* obj,
                                   std::vector<Variable*>& marked);

// The same for the value of a whole object, one arm of a conditional included.
static void mark_value_temps(const IrNode* value, const Variable* obj,
                             std::vector<Variable*>& marked) {
    while (value && (value->kind == IrKind::Materialize || value->kind == IrKind::VarDecl
                     || value->kind == IrKind::LValueToRValue || value->kind == IrKind::ExprBlock))
        value = value->children.empty() ? nullptr : value->children.back().get();
    if (value && value->kind == IrKind::Ternary && value->children.size() == 3) {
        mark_value_temps(value->children[1].get(), obj, marked);
        mark_value_temps(value->children[2].get(), obj, marked);
        return;
    }
    mark_aggregate_element_temps(value, obj, marked);
}

// The temporaries the reference initialised with `init` binds, and those that
// live as long as one of them: bound to a reference member of an aggregate the
// reference is bound to (`const Rf& r = Rf{S(2)};`), the array of a list in it.
// In `marked` a temporary follows what lives as long as it.
static void mark_reference_temps(const IrNode* init, const Variable* obj,
                                 std::vector<Variable*>& marked) {
    std::vector<Variable*> bound;
    collect_ref_bound_temps(init, bound);
    if (bound.empty()) return;
    std::vector<std::pair<const Variable*, const IrNode*>> writers;
    collect_temp_writers(*init, writers);
    for (Variable* v : bound) {
        if (!v || v == obj || v->bound_in_parens
            || std::find(marked.begin(), marked.end(), v) != marked.end())
            continue;
        for (const auto& [t, w] : writers) {
            if (t != v) continue;
            if (w->kind == IrKind::Assign) {
                mark_member_assignment(*w, v, marked);
                continue;
            }
            mark_value_temps(w, v, marked);
        }
        v->lives_with_declaration = true;
        marked.push_back(v);
    }
}

// The same for the element of type `ft` of an aggregate initialised with `ch`.
static void mark_element_temps(const IrNode* ch, TypePtr ft, const Variable* obj,
                               std::vector<Variable*>& marked) {
    if (!ch || !ft) return;
    if (ft->kind == TypeKind::Reference) {
        mark_reference_temps(ch, obj, marked);
    } else if (callable_select::is_initializer_list_type(ft)) {
        // The list is the element itself: its array lives as long as the
        // object ([dcl.init.list]/6).
        mark_list_array(ch, marked);
    } else if (ft->kind == TypeKind::Struct || ft->kind == TypeKind::Array) {
        mark_aggregate_element_temps(ch, obj, marked);
    }
}

static void collect_extended_temps(const IrNode& e, std::vector<Variable*>& out) {
    if (e.var_ref && e.var_ref->lives_with_declaration) out.push_back(e.var_ref);
    for (const auto& c : e.children)
        if (c) collect_extended_temps(*c, out);
}

bool Lowerer::element_extends_temps(const IrNode& value, TypePtr type,
                                    std::vector<Variable*>* temps) {
    std::vector<Variable*> before, marked;
    collect_extended_temps(value, before);
    mark_element_temps(&value, type, nullptr, marked);
    // Only a question here: whether the object the element belongs to outlives
    // the full-expression is known to its declaration, which marks them itself.
    for (Variable* v : marked)
        if (std::find(before.begin(), before.end(), v) == before.end())
            v->lives_with_declaration = false;
    if (temps) temps->insert(temps->end(), marked.begin(), marked.end());
    return !marked.empty();
}

// Contract in lower_internal.h.
void Lowerer::extend_omitted_element_temps(const IrNode& init) {
    if (omitted_element_temps_.empty()) return;
    std::vector<Variable*> before, marked;
    collect_extended_temps(init, before);
    mark_value_temps(&init, nullptr, marked);
    for (Variable* v : marked)
        if (!omitted_element_temps_.count(v)
            && std::find(before.begin(), before.end(), v) == before.end())
            v->lives_with_declaration = false;
}

std::vector<Variable*> Lowerer::extend_reference_init_temps(const IrNode* init) {
    std::vector<Variable*> marked;
    if (init) mark_reference_temps(init, nullptr, marked);
    return marked;
}

std::vector<Variable*> Lowerer::extend_aggregate_init_reference_temps(const IrNode& init) {
    std::vector<Variable*> marked;
    mark_aggregate_element_temps(&init, nullptr, marked);
    return marked;
}

// [dcl.init.list]/6: the array of an `initializer_list` lives as long as the
// object it initialises, and `IL m = IL{a, b}` initialises `m` itself
// ([dcl.init.general]/16.6.1). `e` gives the value of that object: the list
// built in a block of its own, or a conditional or a comma that yields one.
static void mark_list_array(const IrNode* e, std::vector<Variable*>& marked) {
    while (e && (e->kind == IrKind::LValueToRValue || e->kind == IrKind::Materialize)
           && !e->children.empty())
        e = e->children[0].get();
    if (!e || !callable_select::is_initializer_list_type(e->type)) return;
    if (e->kind == IrKind::Ternary && e->children.size() == 3) {
        mark_list_array(e->children[1].get(), marked);
        mark_list_array(e->children[2].get(), marked);
        return;
    }
    if (e->kind != IrKind::ExprBlock || e->children.empty() || !e->children.back()) return;
    const IrNode* tail = e->children.back().get();
    if (tail->kind == IrKind::LValueToRValue && !tail->children.empty()) tail = tail->children[0].get();
    if (tail->kind != IrKind::VarRef) return mark_list_array(tail, marked);
    for (const auto& s : e->children) {
        if (!s || s->kind != IrKind::ExprStmt || s->children.empty() || !s->children[0]) continue;
        const IrNode& a = *s->children[0];
        if (a.kind != IrKind::Assign || a.children.size() != 2 || !a.children[0] || !a.children[1]
            || a.children[0]->kind != IrKind::FieldAccess || a.children[1]->kind != IrKind::UnaryOp
            || a.children[1]->un_op != UnOp::AddrOf)
            continue;
        const IrNode* list = member_place_root(a.children[0].get());
        const IrNode* array = member_place_root(a.children[1]->children[0].get());
        if (list && list->kind == IrKind::VarRef && list->var_ref == tail->var_ref && array
            && array->kind == IrKind::VarRef && array->var_ref && !array->var_ref->bound_in_parens
            && array->var_ref->type
            && array->var_ref->type->kind == TypeKind::Array) {
            // An element of the array may hold a list or a reference itself.
            for (const auto& el : e->children) {
                if (el && el->kind == IrKind::VarDecl && el->var_ref == array->var_ref
                    && !el->children.empty())
                    mark_aggregate_element_temps(el->children.back().get(), array->var_ref, marked);
                if (el && el->kind == IrKind::ExprStmt && !el->children.empty() && el->children[0])
                    mark_member_assignment(*el->children[0], array->var_ref, marked);
            }
            array->var_ref->lives_with_declaration = true;
            marked.push_back(array->var_ref);
        }
    }
}

// `init` initialises such a list, or a closure with init-captures of it (each a
// variable of its own, [expr.prim.lambda.capture]/6).
std::vector<Variable*> Lowerer::extend_list_init_arrays(const IrNode& init) {
    std::vector<Variable*> marked;
    if (callable_select::is_initializer_list_type(init.type)) {
        mark_list_array(&init, marked);
    } else if (init.kind == IrKind::Construct && !init.callee && init.class_ref
               && class_is_lambda_closure(init.class_ref)) {
        for (std::size_t k = 0; k < result_lend::construct_arg_count(init); ++k) {
            const IrNode* c = result_lend::construct_arg(init, k);
            if (!c) continue;
            mark_list_array(c, marked);
            mark_aggregate_element_temps(c, nullptr, marked);
        }
    }
    return marked;
}
// The value the class object of the declaration `decl` is initialised with.
static const IrNode* initializer_of_declared_object(const IrNode& decl) {
    const Variable* obj = declared_object_of(decl);
    if (!obj || !obj->type || obj->type->kind != TypeKind::Struct) return nullptr;
    const IrNode* vd = declaration_of(decl, obj);
    return vd && !vd->children.empty() && vd->children.back() && vd->children.back()->type == obj->type
               ? vd->children.back().get() : nullptr;
}

static void mark_reference_member_temps(const IrNode& node, const Variable* obj,
                                        std::vector<Variable*>& marked) {
    if (node.kind == IrKind::Block) {
        for (const auto& c : node.children)
            if (c) mark_reference_member_temps(*c, obj, marked);
        return;
    }
    // The members after one with a destructor (`ladder_aggregate_init`).
    if (node.kind == IrKind::Try && !node.children.empty() && node.children[0]) {
        mark_reference_member_temps(*node.children[0], obj, marked);
        return;
    }
    if (node.kind == IrKind::VarDecl && node.var_ref == obj && !node.children.empty()) {
        // `A a = A{…};` and `A a = c ? A{…} : A{…};` too: the prvalue is the
        // object itself ([dcl.init.general]/16.6.1).
        mark_value_temps(node.children.back().get(), obj, marked);
        return;
    }
    if (node.kind != IrKind::ExprStmt || node.children.empty() || !node.children[0])
        return;
    mark_member_assignment(*node.children[0], obj, marked);
}

// Contract in lower_internal.h.
void Lowerer::keep_paren_bound_temps_short(const IrNode& built, const Variable* obj) {
    std::vector<Variable*> before, marked;
    collect_extended_temps(built, before);
    if (obj) mark_reference_member_temps(built, obj, marked);
    else mark_value_temps(&built, nullptr, marked);
    for (Variable* v : marked) {
        if (std::find(before.begin(), before.end(), v) != before.end()) continue;
        v->lives_with_declaration = false;
        v->bound_in_parens = true;
    }
}

// The same for `a`, when it initialises an element of `obj`.
static void mark_member_assignment(const IrNode& a, const Variable* obj,
                                   std::vector<Variable*>& marked) {
    if (a.kind != IrKind::Assign || a.children.size() != 2 || !a.children[0]
        || !a.children[1])
        return;
    const IrNode* lhs = a.children[0].get();
    if (!lhs->type || (lhs->kind != IrKind::FieldAccess && lhs->kind != IrKind::Subscript))
        return;
    const IrNode* root = member_place_root(lhs);
    if (!root || root->kind != IrKind::VarRef || root->var_ref != obj) return;
    mark_element_temps(a.children[1].get(), lhs->type, obj, marked);
}

static void extend_aggregate_reference_member_temps(const IrNode& decl,
                                                    const Node& vd) {
    if (vd.kind != NodeKind::VarDecl || vd.children.size() < 3 || !vd.children.back())
        return;
    const Variable* obj = declared_object_of(decl);
    if (!obj || !obj->type || (obj->type->kind != TypeKind::Struct
                               && obj->type->kind != TypeKind::Array))
        return;
    std::vector<Variable*> marked;
    mark_reference_member_temps(decl, obj, marked);
}

// #2743 — a by-reference INIT-CAPTURE (`[&r = static_cast<const R&>(R(2))]`)
// declares a reference ([expr.prim.lambda.capture]/6), so a temporary it
// binds persists as long as that reference ([class.temporary]/6), i.e. as
// long as the closure object. When the declared object IS the closure
// (`auto f = [&r = …] {…};`, `auto f{[…]{…}}`, in a block or in an if / for
// init-statement), its declaration lowers to `VarDecl f (Construct
// __lambda_N …)` — an aggregate `Construct` (no callee) whose children are
// the captures in field order; a child stored into a REFERENCE field is the
// binding of a by-reference capture. The temporaries it binds
// (`collect_ref_bound_temps`) get `lives_with_declaration`, exactly as an
// aggregate's reference member does (#2504). A plain `[&x]` binds no
// temporary, and a by-copy capture's field is not a reference, so neither
// is touched. Not extended, as in clang: a closure that is itself a
// temporary (`F g = F([&r = …]{…})`, a `std::function` built from it).
static void extend_closure_reference_capture_temps(const IrNode& decl) {
    const Variable* obj = declared_object_of(decl);
    if (!obj || !obj->type || obj->type->kind != TypeKind::Struct) return;
    const IrNode* vd = declaration_of(decl, obj);
    if (!vd || vd->children.empty() || !vd->children.back()) return;
    const IrNode& init = *vd->children.back();
    if (init.kind != IrKind::Construct || init.callee || !init.class_ref
        || init.type != obj->type || !class_is_lambda_closure(init.class_ref))
        return;
    const Class& c = *init.class_ref;
    const std::vector<int> slots = result_lend::aggregate_child_slots(init);
    for (std::size_t k = 0; k < slots.size(); ++k) {
        if (slots[k] < 0) continue;
        const std::size_t i = static_cast<std::size_t>(slots[k]);
        if (i >= c.fields.size() || !c.fields[i].type
            || c.fields[i].type->kind != TypeKind::Reference)
            continue;
        std::vector<Variable*> bound;
        collect_ref_bound_temps(result_lend::construct_arg(init, k), bound);
        for (Variable* v : bound)
            if (v && v != obj) v->lives_with_declaration = true;
    }
}

// Appends to `seq` the destruction of each element of the array `v` whose
// construction leaves a mark (`mark_ctor_progress`), the last first; it runs
// for the elements that are built.
void Lowerer::end_built_elements(IrNode& seq, Variable* v, const Node& src) {
    if (!v || !v->type || v->type->kind != TypeKind::Array || !array_element_needs_dtor_call(v->type)) return;
    auto base = make_node(IrKind::VarRef, src);
    base->var_ref = v;
    base->type = v->type;
    auto all = make_node(IrKind::Block, src);
    emit_array_dtor_calls(*all, *base, v->type, src, nullptr, 0);
    const std::size_t n = array_flat_len(v->type);
    if (all->children.size() != n) return;
    for (std::size_t k = n; k-- > 0;) {
        if (!ctor_progress_slots_.count({v, k})) continue;
        IrNodePtr& end = all->children[n - 1 - k];
        end->ctor_progress_var = v;
        end->ctor_progress_index = static_cast<int>(k);
        end->ctor_progress_guard = true;
        seq.children.push_back(std::move(end));
    }
}

// [stmt.dcl]/4 + [basic.start.term]/1 (#640) — a block-scope variable
// with static storage duration is initialised the FIRST time control
// passes through its declaration and destroyed at program exit.
//
// The interpreter already gates a bare `VarDecl` on `static_inited`,
// which covers scalars (`static int n = 0;`). Every class type with a
// constructor lowers to more than one node — typically
// `Block(VarDecl x, ExprStmt(Call ctor, &x))`, plus argument temps —
// and the sibling statements have no gate at all, so the ctor re-ran
// on every call. Rather than teach the interpreter about statement
// groups, wrap the whole declaration in an explicit once-guard:
//
//     static bool __static_guard_N;            // gated VarDecl, false
//     if (!__static_guard_N) {
//         __static_guard_N = true;             // set BEFORE the init,
//         try {                                //  so RE-ENTRY sees it
//             <the declaration + its initialisation>   //  as done
//             <dtors of the initialiser's temps>
//         } catch (...) {
//             __static_guard_N = false;        // ...but a THROW undoes
//             throw;                           //  it: [stmt.dcl]/4
//         }                                    //  retries on the next
//     }                                        //  pass (#651)
//
// The two paths out of the initialiser are deliberately different.
// Recursive re-entry must NOT construct twice (UB, but a second
// construction or a hang is the worst possible answer), so the flag
// goes up front. An initializer that exits by throwing, by contrast,
// leaves the object unconstructed and the standard requires the next
// pass to try again — hence the catch-all that lowers the flag and
// rethrows. The flag doubles as the "was it constructed?" record for
// the exit-time destructor: `Module::StaticLocalDtor::guard`.
//
// The guard shares the object's storage class, so a `thread_local`
// object initialises once PER THREAD.
//
// Destruction goes on `Module::static_local_dtors` instead of the
// enclosing block's cleanup list — a static outlives the call that
// built it, so its dtor belongs at program exit, in reverse order of
// the constructions the backend actually observed — at its thread's
// exit for a `thread_local` object (#3206).
IrNodePtr Lowerer::wrap_static_local_once(IrNodePtr decl,
                                          std::vector<Variable*> decl_locals,
                                          std::vector<Variable*> init_temps,
                                          const Node& src,
                                          bool has_static,
                                          bool has_thread_local) {
    if (!decl || !current_fn_) return decl;
    Variable* obj = declared_object_of(*decl);
    if (!obj) return decl;
    if (has_static) obj->is_static = true;
    if (has_thread_local) obj->is_thread_local = true;
    // #2175 — a static / thread_local REFERENCE: the temporaries its
    // initialiser binds (`static const long& r = gi;` —
    // [dcl.init.ref]/5.4.2 — a prvalue `= mk()`, one per arm of
    // `flag ? gi : gj`, the tail of `((void)0, gj)`) live as long as
    // the reference does ([class.temporary]/6), so they take its
    // storage class, exactly as a namespace-scope reference's
    // initialiser temporaries are module-static
    // (`lower_global_initializers`). Left in the call frame, their
    // slots were reused by the next call and the reference read
    // whatever landed there. The STORAGE of every temporary minted by
    // the declaration is promoted — no IR shape is matched, as the
    // global leg promotes every `init_temps` slot; the initialiser runs
    // once, so a full-expression temporary in a static cell is still
    // built and destroyed exactly once. WHEN a class temporary is
    // destroyed is the [class.temporary]/6 question: one the reference
    // binds (`collect_ref_bound_temps`) gets `lives_with_declaration`,
    // so the B7 loop below destroys it at program exit; any other
    // (`S{4}.get()`'s object) still dies at the end of the initialiser.
    const bool obj_is_ref =
        obj->type && obj->type->kind == TypeKind::Reference;
    // A slot no node of the declaration writes belongs to a lowering it
    // dropped: no object is ever built there.
    std::vector<std::pair<const Variable*, const IrNode*>> writers;
    collect_temp_writers(*decl, writers);
    const auto written = [&](const Variable* v) {
        for (const auto& w : writers) if (w.first == v) return true;
        return false;
    };
    std::unordered_map<Variable*, Variable*> arm_flags;
    if (obj_is_ref) {
        for (Variable* tmp : init_temps) {
            if (!tmp || tmp == obj) continue;
            if (tmp->is_temp ? !written(tmp)
                             : !callable_select::is_initializer_list_type(tmp->type))
                continue;
            // An object another one is built out of (`W{D{8}, 9}`'s
            // `D{8}`) keeps the slot its reader lends it.
            if (tmp->relocated_by_read) continue;
            if (tmp->discarded_operand_temp) continue;   // ended in the initialiser
            tmp->is_static = obj->is_static;
            tmp->is_thread_local = obj->is_thread_local;
        }
        std::vector<Variable*> bound;
        IrNode* bound_init = nullptr;
        if (const IrNode* vd = declaration_of(*decl, obj);
            vd && !vd->children.empty())   // `decl` is this function's own
            bound_init = vd->children.back().get();
        if (bound_init) mark_reference_temps(bound_init, obj, bound);
        std::vector<Variable*> bound_classes;
        for (Variable* tmp : bound) {
            if (tmp != obj
                && std::find(init_temps.begin(), init_temps.end(), tmp)
                       != init_temps.end()) {
                tmp->lives_with_declaration = true;
                if (emit_local_dtor_call(tmp, src))
                    bound_classes.push_back(tmp);
            }
        }
        // One that ends with the initialiser instead, below.
        for (Variable* tmp : decl_locals)
            if (tmp && tmp != obj && tmp->is_temp && !tmp->lives_with_declaration
                && written(tmp) && emit_local_dtor_call(tmp, src))
                bound_classes.push_back(tmp);
        if (bound_init && !bound_classes.empty())
            flag_conditional_bound_temps(*bound_init, bound_classes, src,
                                         arm_flags);
    } else {
        // An aggregate's (`static Rf g = {c ? S(1) : S(2)};`).
        std::vector<Variable*> kept;
        for (Variable* tmp : decl_locals) {
            if (!tmp || tmp == obj || !tmp->lives_with_declaration) continue;
            tmp->is_static = obj->is_static;
            tmp->is_thread_local = obj->is_thread_local;
            kept.push_back(tmp);
        }
        if (!kept.empty())
            flag_conditional_bound_temps(*decl, kept, src, arm_flags);
    }

    // A single `VarDecl` is already gated by the backend's own
    // first-reach check — leave the IR (and its goldens) exactly as
    // it was. Only a declaration that fanned out into sibling
    // statements needs the explicit guard.
    const bool needs_guard =
        !(decl->kind == IrKind::VarDecl && decl_locals.empty());
    if (!needs_guard) {
        if (auto d = emit_local_dtor_call(obj, src))
            module_->static_local_dtors.push_back({obj, std::move(d), nullptr});
        return decl;
    }

    auto guard = std::make_unique<Variable>();
    std::string nm = "__static_guard_";
    nm.append(std::to_string(temp_counter_++));
    guard->name = st_.intern(nm);
    guard->type = module_->types.bool_t();
    guard->start_loc = src.start_loc;
    guard->ast_back = &src;
    guard->is_static = !has_thread_local;
    guard->is_thread_local = has_thread_local;
    Variable* gp = guard.get();
    current_fn_->locals.push_back(std::move(guard));

    if (auto d = emit_local_dtor_call(obj, src))
        module_->static_local_dtors.push_back({obj, std::move(d), gp});

    auto guard_read = [&]() {
        auto ref = make_node(IrKind::VarRef, src);
        ref->var_ref = gp;
        ref->type = gp->type;
        auto load = make_node(IrKind::LValueToRValue, src);
        load->type = gp->type;
        load->children.push_back(std::move(ref));
        return load;
    };

    auto not_yet = make_node(IrKind::UnaryOp, src);
    not_yet->un_op = UnOp::LogicalNot;
    not_yet->type = gp->type;
    not_yet->children.push_back(guard_read());

    auto set_guard = [&](bool to) {
        auto assign = make_node(IrKind::Assign, src);
        assign->type = gp->type;
        auto lhs = make_node(IrKind::VarRef, src);
        lhs->var_ref = gp;
        lhs->type = gp->type;
        auto rhs = make_node(IrKind::BoolConst, src);
        rhs->bool_value = to;
        rhs->type = gp->type;
        assign->children.push_back(std::move(lhs));
        assign->children.push_back(std::move(rhs));
        auto stmt = make_node(IrKind::ExprStmt, src);
        stmt->children.push_back(std::move(assign));
        return stmt;
    };

    // [except.ctor]/3, [stmt.dcl]/4 — the elements built of an array in static
    // storage, the declared one and those of its lists (#1145), end when an
    // exception leaves the initialisation: behind the temporaries of it, and
    // before the once-guard lets the next pass try again.
    auto built_elements = make_node(IrKind::Block, src);
    for (auto it = decl_locals.rbegin(); it != decl_locals.rend(); ++it)
        if (*it != obj && (*it)->lives_with_declaration) end_built_elements(*built_elements, *it, src);
    end_built_elements(*built_elements, obj, src);
    if (!built_elements->children.empty())
        decl = guard_with_unwind_cleanup(std::move(decl), std::move(built_elements), src);

    auto init = make_node(IrKind::Block, src);
    init->children.push_back(std::move(decl));
    for (auto it = decl_locals.rbegin(); it != decl_locals.rend(); ++it) {
        if (*it == obj) continue;
        // #1050 B7 (#1002) — a temporary that lives WITH the declared
        // object (a static `initializer_list`'s backing array) is
        // promoted alongside it and destroyed with it, never at the end
        // of the initializer. Its static destructor is registered after
        // the object's (the object's entry was pushed above this loop);
        // the module's static-destructor run order is what makes the
        // array die after the list (`end ~P ~E2 ~E1`, review probe r2e).
        if ((*it)->lives_with_declaration) {
            (*it)->is_static = obj->is_static;
            (*it)->is_thread_local = obj->is_thread_local;
            // #2175 — a bound temporary has no `VarDecl` of its own, so it
            // is never in the backend's record of reached declarations: its
            // exit-time destructor is filed under the declared OBJECT, whose
            // declaration is, behind the object's own. One bound in an
            // arm of a conditional (`flag ? S{1} : S{2}`) was built only
            // when that arm ran, which its own flag records; the
            // declaration's guard still says the initialisation completed.
            if (auto d = emit_local_dtor_call(*it, src)) {
                Variable* flag = gp;
                if (auto af = arm_flags.find(*it); af != arm_flags.end()) {
                    flag = af->second;
                    auto guarded = make_node(IrKind::If, src);
                    guarded->children.push_back(guard_read());
                    guarded->children.push_back(std::move(d));
                    d = std::move(guarded);
                }
                module_->static_local_dtors.push_back(
                    {obj, std::move(d), flag});
            }
            continue;
        }
        if ((*it)->is_temp && !written(*it)) continue;
        if (auto d = emit_local_dtor_call(*it, src)) {
            if (auto af = arm_flags.find(*it); af != arm_flags.end()) {
                auto made = make_node(IrKind::VarRef, src);
                made->var_ref = af->second;
                made->type = af->second->type;
                auto guarded = make_node(IrKind::If, src);
                guarded->children.push_back(to_rvalue(std::move(made)));
                guarded->children.push_back(std::move(d));
                d = std::move(guarded);
            }
            init->children.push_back(std::move(d));
        }
    }

    // #2385 — the initialisation is COMPLETE here: set the flag again so
    // the backend can file the object in its order of completed
    // construction ([basic.start.term]/3) — an object completed inside
    // this initializer (a nested static, a global initialised on first
    // use) is destroyed after this one. The first `= true` (below) stays
    // before the initialisation: it is the recursion gate.
    init->children.push_back(set_guard(true));

    // catch (...) { __static_guard_N = false; throw; } — [stmt.dcl]/4
    // retry (#651). `type`/`class_ref`/`var_ref` all null is the
    // wildcard handler; the operand-less Throw is a real rethrow.
    auto handler_body = make_node(IrKind::Block, src);
    handler_body->children.push_back(set_guard(false));
    handler_body->children.push_back(make_node(IrKind::Throw, src));
    auto handler = make_node(IrKind::Catch, src);
    handler->children.push_back(std::move(handler_body));

    auto guarded = make_node(IrKind::Try, src);
    guarded->children.push_back(std::move(init));
    guarded->children.push_back(std::move(handler));

    auto body = make_node(IrKind::Block, src);
    body->children.push_back(set_guard(true));
    body->children.push_back(std::move(guarded));

    auto gate = make_node(IrKind::If, src);
    gate->children.push_back(std::move(not_yet));
    gate->children.push_back(std::move(body));

    auto out = make_node(IrKind::Block, src);
    {
        auto gdecl = make_node(IrKind::VarDecl, src);
        gdecl->var_ref = gp;
        out->children.push_back(std::move(gdecl));
    }
    out->children.push_back(std::move(gate));
    return out;
}

// The end of the lifetime of the coroutine-frame object `place_n`
// (`__frame->member`), written down by the statement `n` (ast.h
// `ends_spilled_local`).
IrNodePtr Lowerer::lower_spilled_local_end(const Node& place_n, const Node& n) {
    if (place_n.kind != NodeKind::MemberAccess) return make_node(IrKind::Block, n);
    if (place_n.children.size() > 1 && place_n.children[1]
        && names_temporaries(place_n.children[1]->text))
        return lower_temporaries_end(place_n.children[1]->text, n);
    IrNodePtr end = lower_spilled_object_end(place_n, n);
    const std::string_view group =
        place_n.children.size() > 1 && place_n.children[1]
            ? extended_temps_group(place_n.children[1]->text) : std::string_view{};
    if (group.empty()) return end;
    auto both = make_node(IrKind::Block, n);
    both->children.push_back(std::move(end));
    both->children.push_back(lower_temporaries_end(group, n));
    return both;
}

IrNodePtr Lowerer::lower_spilled_object_end(const Node& place_n, const Node& n) {
    IrNodePtr place = lower_expr(place_n);
    // #2614 — an array member: its elements, last first ([stmt.dcl]/3,
    // as `emit_local_dtor_call` destroys an array local).
    if (place && place->type && place->type->kind == TypeKind::Array) {
        if (!array_element_needs_dtor_call(place->type))
            return make_node(IrKind::Block, n);
        auto seq = make_node(IrKind::Block, n);
        emit_array_dtor_calls(*seq, *place, place->type, n, nullptr, 0);
        // A scope's cleanup, as the array local's own would be: one
        // element's destructor exiting by an exception leaves the rest
        // to be destroyed under it ([except.ctor]/2, #3212).
        seq->cleanup = std::move(seq->children);
        seq->children.clear();
        return seq;
    }
    if (!place || !place->type || place->type->kind != TypeKind::Struct
        || !place->type->class_def)
        return make_node(IrKind::Block, n);
    Class* cls = place->type->class_def;
    Function* dtor = find_dtor(cls);
    if (!dtor) return make_node(IrKind::Block, n);
    TypePtr t = place->type;
    bool first = true;
    auto lv = [&]() -> IrNodePtr {
        if (first) { first = false; return std::move(place); }
        return lower_expr(place_n);
    };
    IrNodePtr d = build_complete_destruction(cls, t, dtor, lv, n);
    return d ? std::move(d) : make_node(IrKind::Block, n);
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
    // A stand-alone attribute statement — `[[fallthrough]];` inside a
    // switch is the one that matters — parses as
    // ExprStmt(AttributeList) (expr_stmt.cpp). It has no runtime
    // effect, so lower it to the IR's no-op instead of letting
    // lower_expr hand back a Placeholder for the AttributeList (#792).
    // #496's validate_fallthrough already rejects the misplaced ones,
    // so anything reaching here is a well-placed no-op.
    if (n.children.size() == 1 && n.children[0]
        && n.children[0]->kind == NodeKind::AttributeList) {
        return make_node(IrKind::Block, n);
    }
    // #2095 — the end of a coroutine local's lifetime (ast.h
    // `ends_spilled_local`). A spilled local (`__frame->member`) is
    // destroyed in its member, as its declaration's scope exit would
    // have; a reference member destroys nothing, and a local that stayed
    // a plain local (`NameRef`) is destroyed by its own scope.
    if (n.ends_spilled_local) {
        // Several objects (a coroutine state's own: the promise, then the
        // parameter copies) are one scope's cleanup: an exception out of
        // one destructor leaves the rest to run ([except.ctor]/2, #3212).
        if (n.children.size() > 1) {
            auto all = make_node(IrKind::Block, n);
            for (const auto& c : n.children)
                if (c) all->cleanup.push_back(lower_spilled_local_end(*c, n));
            return all;
        }
        if (n.children.empty() || !n.children[0]) return make_node(IrKind::Block, n);
        return lower_spilled_local_end(*n.children[0], n);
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
    IrNodePtr enclosing_ends = std::exchange(built_array_ends_, nullptr);
    FullExprFrame frame(*this, FrameKind::FullExpr);
    auto out = make_node(IrKind::ExprStmt, n);
    if (!n.children.empty() && n.children[0]) {
        // #1173 — the value of an expression statement is DISCARDED,
        // and a discarded class prvalue materialises a temporary the
        // frame above destroys at the `;` ([class.temporary]/4). The
        // shapes that already own a registered slot (`T(3);`,
        // `T{3};`) pass through unchanged; a by-value call result
        // (`f(1);`) gets the slot it never had.
        out->children.push_back(
            own_discarded_value(lower_expr(*n.children[0]),
                                *n.children[0]));
    }
    out = frame.close_around(std::move(out), n);
    IrNodePtr ends = std::exchange(built_array_ends_, std::move(enclosing_ends));
    return ends ? guard_with_unwind_cleanup(std::move(out), std::move(ends), n) : std::move(out);
}

IrNodePtr Lowerer::throw_default_constructed(Class* cls, const Node& src) {
    if (!cls) return nullptr;
    auto list = std::make_unique<Node>();
    list->kind = NodeKind::InitList;
    list->start_loc = src.start_loc;
    list->end_loc = src.end_loc;
    const Node& synth = own_synth_node(std::move(list));
    TypePtr t = module_->types.struct_of(cls);
    IrNodePtr raw = lower_class_construct(synth, cls, t);
    if (!raw || raw->kind == IrKind::Placeholder) return nullptr;
    auto out = make_node(IrKind::Throw, src);
    out->type = t;
    out->class_ref = cls;
    out->children.push_back(own_throw_object(std::move(raw), t, src,
                                             InitCategory::AsWritten));
    return out;
}

IrNodePtr Lowerer::lower_throw(const Node& n) {
    auto out = make_node(IrKind::Throw, n);
    if (!n.children.empty() && n.children[0]) {
        // #1149 (#1050 B8's largest remaining bypass) — [except.throw]/3:
        // the exception object is COPY-INITIALISED from the operand.
        // It used to be `to_rvalue(lower_expr(operand))` — a bitwise
        // IMAGE of a live local, handed to the runtime while the
        // local's destructor ran during the unwind, so a `std::string`
        // or `unique_ptr` payload was a use-after-free on catch. It is
        // now the funnel's `ThrowObject` row: an lvalue copies, an
        // xvalue moves, a prvalue elides into the object, and the
        // RUNTIME owns what comes out ([except.throw]/4 — no frame of
        // this function destroys it; `ConsumerOwns` is what revokes the
        // registration `throw S(2);`'s temp used to carry).
        //
        // The exception object's TYPE is the operand's static type with
        // the top-level reference and cv-qualification removed, so a
        // `throw d;` of a derived object throws a `D` — the funnel is
        // handed that type as its slot type and therefore never slices.
        auto raw = lower_expr(*n.children[0]);
        TypePtr obj_t = raw ? raw->type : nullptr;
        while (obj_t && obj_t->kind == TypeKind::Reference) {
            obj_t = obj_t->pointee;
        }
        // [class.copy.elision]/3 — the same implicit-move predicate the
        // `return` operand asks (`implicit_move_category`), plus its
        // try-block clause: `try { S s; throw s; }` MOVES, while
        // `S s; try { throw s; }` copies, because that local outlives
        // the handler.
        const InitCategory cat = raw ? throw_operand_category(*raw)
                                     : InitCategory::AsWritten;
        auto operand = own_throw_object(std::move(raw), obj_t,
                                        *n.children[0], cat);
        // A DECLINED operand (a scalar, or a class this lowering does
        // not pass by address) comes back exactly as it was written,
        // and for an xvalue that is `AddrOf(VarRef x)` typed `int&` —
        // a REFERENCE where [except.throw]/3 wants the object referred
        // to. It reached the runtime as the thrown TYPE too, so
        // `throw static_cast<int&&>(x);` died with "terminate called
        // after throwing an instance of 'int&'" and no `catch (int)`
        // ever matched it. Peel the forwarded `&` (the same one call
        // the funnel's own `peel_early` row makes) and read through.
        if (operand && operand->type
            && operand->type->kind == TypeKind::Reference) {
            peel_forwarded_addrof(operand, nullptr);
            operand = to_rvalue(std::move(operand));
            // `to_rvalue` emits the READ but leaves the reference type
            // on the node (`throw ref();` is `LValueToRValue(Call ref)`
            // typed `int&`), and that type is the one the interpreter
            // raises with. [except.throw]/3 says what it should be, and
            // `obj_t` is already that answer.
            if (operand && operand->type && obj_t
                && operand->type->kind == TypeKind::Reference) {
                operand->type = obj_t;
            }
        }
        // The thrown type is the exception OBJECT's type. Before the
        // funnel this read the operand node's own type, so
        // `throw static_cast<S&&>(s);` stamped `S&&` on the `Throw`
        // and no handler matched (the interpreter terminated with
        // "throwing an instance of 'S&'"); `obj_t` is the [except.throw]/3
        // answer and matches for both spellings.
        out->type = obj_t ? obj_t : (operand ? operand->type : nullptr);
        // #2511 — `throw nullptr;` (or any `std::nullptr_t` operand)
        // throws an object of type `std::nullptr_t`, which its
        // `Pointer(Void)` carrier cannot tell from a thrown `void*`;
        // the exception's own record can ([except.handle]/3.4,
        // `Type::is_nullptr_t`). The operand keeps the carrier: the
        // object is stored as a null `void*`.
        if (out->type && out->type->kind == TypeKind::Pointer
            && !out->type->member_of && out->type->pointee
            && out->type->pointee->kind == TypeKind::Void
            && expr_type_is_nullptr_t(*n.children[0]))
            out->type = module_->types.exception_nullptr_t();
        // wave-d10 residue — [except.handle]/3.3: a thrown `const P*`
        // reaches a `const P*` handler, never a `P*` one, and the IR
        // type cannot tell the two apart. The exception object's type
        // carries the operand's pointee cv (`Type::exc_cv`), read off its
        // static type; unread, the handlers match as before. An array
        // operand throws the pointer it decays to ([except.throw]/3),
        // which is the operand's type here.
        TypePtr thrown_ptr = out->type;
        if (thrown_ptr && thrown_ptr->kind == TypeKind::Array && operand
            && operand->type && operand->type->kind == TypeKind::Pointer)
            thrown_ptr = operand->type;
        if (thrown_ptr && thrown_ptr->kind == TypeKind::Pointer
            && !thrown_ptr->member_of && !thrown_ptr->is_nullptr_t) {
            std::uint32_t cv = 0;
            NodePtr static_t = infer_type(*n.children[0], st_, current_scope_, &reg_);
            if (!static_t || !pointer_cv_chain(static_t.get(), cv)) cv = kExcCvUnknown;
            if (cv) out->type = module_->types.exception_cv_pointer(thrown_ptr, cv);
        }
        out->children.push_back(std::move(operand));
    }
    return out;
}

// #1205 — statement form of the ONE [dcl.init.string] leg: the
// literal's code units become per-element `Assign`s into the array
// lvalue. `lvalue` is the array-typed prefix the caller owns — a
// `VarRef` for a local, a `FieldAccess` for an aggregate member, a
// `Subscript` chain for an element of an array of arrays — and is
// cloned once per element (the tree owns its children). Every slot is
// written, including the null terminator and the tail
// ([dcl.init.string]/3), so the routes that do NOT pre-zero the
// storage get the same answer as the ones that do.
void Lowerer::emit_string_lit_array_init(IrNode& block, const Node& lit,
                                         const IrNode& lvalue,
                                         TypePtr array_type,
                                         const Node& src) {
    TypePtr elem_type = array_type->array.elem;
    const std::vector<std::int64_t> cells =
        string_lit_array_cells(module_->target.info, lit, array_type->array.size);
    for (std::size_t k = 0; k < cells.size(); ++k) {
        auto subscript = make_node(IrKind::Subscript, src);
        subscript->type = elem_type;
        subscript->children.push_back(clone_lvalue_ir(lvalue, src));
        auto idx_const = make_node(IrKind::IntConst, src);
        idx_const->int_value = static_cast<std::int64_t>(k);
        idx_const->type = module_->types.int_t(::target::IntKind::Int);
        subscript->children.push_back(std::move(idx_const));
        auto ch = make_node(IrKind::IntConst, src);
        ch->int_value = cells[k];
        ch->type = elem_type;
        auto assign = make_node(IrKind::Assign, src);
        assign->type = elem_type;
        assign->children.push_back(std::move(subscript));
        assign->children.push_back(std::move(ch));
        auto stmt = make_node(IrKind::ExprStmt, src);
        stmt->children.push_back(std::move(assign));
        block.children.push_back(std::move(stmt));
    }
}

// #1205 — value form of the same leg, for the routes that store a
// VALUE instead of running statements: the prvalue aggregate builder
// (`lower_aggregate_element`) and the namespace-scope initialiser
// (lower_collect.cpp). Same `Construct` shape an array brace list
// yields there (`class_ref == nullptr`), one `IntConst` per element.
IrNodePtr Lowerer::build_string_lit_array_value(const Node& lit,
                                                TypePtr array_type) {
    TypePtr elem_type = array_type->array.elem;
    const std::vector<std::int64_t> cells =
        string_lit_array_cells(module_->target.info, lit, array_type->array.size);
    auto arr = make_node(IrKind::Construct, lit);
    arr->class_ref = nullptr;
    arr->type = array_type;
    for (std::int64_t cell : cells) {
        auto ch = make_node(IrKind::IntConst, lit);
        ch->int_value = cell;
        ch->type = elem_type;
        arr->children.push_back(std::move(ch));
    }
    return arr;
}

// Append per-element assignment IR for an array-typed lvalue prefix
// [dcl.init.aggr]/16 — an element of array type initialised by a clause
// that is not a braced list (and, for a character array, not a string
// literal: [dcl.init.string]) has its braces elided: the clause starts
// the element's own element list.
bool Lowerer::clause_elides_into(const Node& clause, TypePtr elem) {
    if (!elem || elem->kind != TypeKind::Array) return false;
    if (clause.kind == NodeKind::InitList) return false;
    if (string_lit_for_array_init(clause, elem)) return false;
    return true;
}

std::size_t Lowerer::emit_array_elements(IrNode& block, const Node& list,
                                         std::size_t& pos, const IrNode& lhs,
                                         TypePtr arr_type, const Node& src,
                                         std::size_t linear_base, const Node* decl) {
    if (!arr_type || arr_type->kind != TypeKind::Array) return 0;
    TypePtr elem = arr_type->array.elem;
    const std::size_t n = arr_type->array.size;
    std::size_t j = 0;
    for (; j < n && pos < list.children.size(); ++j) {
        const Node* clause = list.children[pos].get();
        if (!clause) { ++pos; continue; }
        auto sub = make_node(IrKind::Subscript, src);
        sub->type = elem;
        sub->children.push_back(clone_lvalue_ir(lhs, src));
        auto idx = make_node(IrKind::IntConst, src);
        idx->int_value = static_cast<std::int64_t>(j);
        idx->type = module_->types.int_t(::target::IntKind::Int);
        sub->children.push_back(std::move(idx));
        if (clause_elides_into(*clause, elem)) {
            // The braces of this element are elided: it takes the next
            // clauses of the SAME list, and the elements of it the list
            // runs out before are value-initialised ([dcl.init.aggr]/5 —
            // for a class element, its default constructor).
            const std::size_t base = linear_base + j * array_flat_len(elem);
            const std::size_t inner = emit_array_elements(
                block, list, pos, *sub, elem, src, base, decl);
            if (inner < elem->array.size)
                emit_array_default_ctors(block, *sub, elem, inner, src, base);
            continue;
        }
        emit_array_assigns(block, *clause, std::move(sub), elem, src, decl);
        ++pos;
    }
    return j;
}

// `{x}` for an element of class type with an `x` of that class: a prvalue `x` is the
// element itself, and a copy constructor may have no body to call
// ([class.copy.ctor]/11), so the element is stored as a plain clause `x` is. Null for
// any other list.
IrNodePtr Lowerer::lower_object_in_list(const Node& list, TypePtr elem) {
    const Node* only = list.children.size() == 1 ? list.children[0].get() : nullptr;
    if (!only || only->kind == NodeKind::DesignatedInit || is_deferred_brace_arg(*only))
        return nullptr;
    IrNodePtr x = lower_expr(*only);
    TypePtr xt = x ? x->type : nullptr;
    if (xt && xt->kind == TypeKind::Reference) xt = xt->pointee;
    if (!xt || xt->kind != TypeKind::Struct || xt->class_def != elem->class_def) return nullptr;
    return own_converted_aggregate_element(std::move(x), elem, source_of_argument(*only, list));
}

IrNodePtr Lowerer::build_array_value(const Node& list, std::size_t& pos,
                                     TypePtr arr_type, const Node& src, const Node* decl) {
    // #2383 — a whole list (not the tail of an elided one): restore the
    // braces an elision into a class element removed.
    if (pos == 0 && &list == &src) normalize_brace_elision(list, arr_type);
    auto out = make_node(IrKind::Construct, src);
    out->class_ref = nullptr;
    out->type = arr_type;
    TypePtr elem = arr_type->array.elem;
    const std::size_t n = arr_type->array.size;
    std::size_t j = 0;
    for (; j < n && pos < list.children.size(); ++j) {
        const Node* clause = list.children[pos].get();
        if (!clause) { ++pos; continue; }
        if (clause_elides_into(*clause, elem)) {
            out->children.push_back(build_array_value(list, pos, elem, src, decl));
            continue;
        }
        ++pos;
        if (elem && elem->kind == TypeKind::Array) {
            if (const Node* str_lit = string_lit_for_array_init(*clause, elem)) {
                out->children.push_back(build_string_lit_array_value(*str_lit, elem));
                continue;
            }
            // A braced sub-list: its own clauses, from its first.
            std::size_t sub_pos = 0;
            out->children.push_back(build_array_value(*clause, sub_pos, elem, *clause, decl));
            continue;
        }
        // #2719 — a braced sub-list for a CLASS element
        // ([dcl.init.aggr]/4.2: the element is copy-initialised from
        // its own initializer-clause, i.e. list-initialised). Plain
        // `lower_expr` on an `InitList` has no target type and
        // answered the "multi-element brace-init" Placeholder, so
        // `P g[2] = {{1, 2}, {3, 4}};` (namespace scope, a static
        // member) and the default member initializer that routes here
        // trapped. The element type is in hand: a list that is
        // constructor selection ([over.match.list]) builds the
        // ctor-running `Construct` every function-less initialiser
        // uses (`build_global_ctor_construct`, as for the unreached
        // tail below); otherwise it is aggregate initialisation
        // (`lower_aggregate_element` -> `lower_class_construct`).
        // An `initializer_list` constructor, asked first, is called as a
        // default member initializer calls one (#2748). Its array and its
        // list are temporaries of the initializer, which end with it
        // ([dcl.init.list]/6, [class.temporary]/5).
        if (clause->kind == NodeKind::InitList && elem
            && elem->kind == TypeKind::Struct && elem->class_def) {
            Class* ec = elem->class_def;
            Class* il_cls = nullptr;
            IrNodePtr ir;
            if (IrNodePtr list = lower_list_element(*clause, elem)) {
                ir = std::move(list);
            } else if (Function* il_ctor =
                           select_il_ctor(ec, *clause, /*arg_types=*/nullptr, il_cls)) {
                ir = own_constructed_element(
                    build_il_ctor_construct_expr(elem, *clause, il_ctor, il_cls), elem, *clause);
            } else if (list_init_needs_call(ec, *clause)) {
                std::vector<const Node*> args;
                for (const auto& a : clause->children)
                    if (a) args.push_back(a.get());
                ir = own_constructed_element(
                    build_global_ctor_construct(*clause, elem, args), elem, *clause);
                if (!ir) ir = lower_object_in_list(*clause, elem);
            } else {
                ir = lower_aggregate_element(*clause, elem, /*decl_type=*/nullptr);
            }
            if (!ir)
                ir = placeholder(*clause, "array element: braced list for a "
                                          "class element not lowered");
            out->children.push_back(std::move(ir));
            continue;
        }
        // #924 / #1046 — an element through the ownership funnel (see
        // `lower_global_initializers`).
        auto ir = own_converted_aggregate_element(lower_expr(*clause), elem, *clause, decl);
        if (ir) out->children.push_back(std::move(ir));
    }
    // [dcl.init.aggr]/5 — the elements no clause reached are value-
    // initialised. A scalar's zero is the static block's own; a class
    // element runs its default constructor, at every depth (the value
    // must name each one: a missing trailing element of a class array
    // would otherwise never be constructed).
    TypePtr innermost = elem;
    while (innermost && innermost->kind == TypeKind::Array)
        innermost = innermost->array.elem;
    if (j < n && innermost && innermost->kind == TypeKind::Struct
        && innermost->class_def
        && (empty_list_runs_ctor(innermost->class_def) || empty_list_builds_elements(innermost->class_def))) {
        for (; j < n; ++j) {
            if (elem->kind == TypeKind::Array) {
                const Node& empty = synth_empty_node(NodeKind::InitList, src);
                std::size_t none = 0;
                out->children.push_back(build_array_value(empty, none, elem, src));
                continue;
            }
            auto ctor = class_needs_ctor_call(elem->class_def, 0) && !empty_list_builds_elements(elem->class_def)
                ? own_constructed_element(
                      build_global_ctor_construct(src, elem, {}), elem, src)
                : build_omitted_element(elem, src);
            if (!ctor)
                ctor = placeholder(src, "array element: no default constructor "
                                        "to value-initialise it ([dcl.init.aggr]/5)");
            out->children.push_back(std::move(ctor));
        }
    }
    return out;
}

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
                          const Node& src, const Node* decl) {
    // #1205 — `char n[2][4] = {"ab", "cd"};`: the element of an array
    // OF ARRAYS is itself initialised from a string literal
    // ([dcl.init.string]), element-wise. Without this the `StringConst`
    // was stored into the inner array's slot and `n[0][0]` trapped
    // ("Subscript base isn't an array value"), exactly as the top-level
    // `char a[4] = "abc"` did before #618 — same leg, one level down.
    if (const Node* str_lit = string_lit_for_array_init(elem_ast, elem_type)) {
        emit_string_lit_array_init(block, *str_lit, *lhs_prefix,
                                    elem_type, src);
        return;
    }
    if (elem_ast.kind == NodeKind::InitList
        && elem_type
        && elem_type->kind == TypeKind::Array) {
        const std::uint32_t inner_len = elem_type->array.size;
        // [dcl.init.aggr]/16 — the sub-list's clauses, with brace
        // elision into a deeper array dimension.
        std::size_t sub_pos = 0;
        const std::size_t reached = emit_array_elements(
            block, elem_ast, sub_pos, *lhs_prefix, elem_type, src, 0, decl);
        // Trailing elided slots of an inner dimension value-initialise
        // ([dcl.init.aggr]/4) — for a class element that means its
        // default ctor, not just the zero-fill `default_value` already
        // gave us (#629).
        if (reached < inner_len) {
            emit_array_default_ctors(block, *lhs_prefix, elem_type,
                                      reached, src);
        }
        return;
    }
    // Array-of-class element with a nested brace list, e.g.
    // `P arr[2] = {{1,2},{3,4}};` (#597). `lhs_prefix` is the
    // per-slot lvalue (`Subscript(VarRef(arr), k)`); decompose the
    // element the same way a class MEMBER's nested array field does
    // (lower_class_init.cpp's `emit_class_aggregate_assigns`): a real
    // ctor call when the element class needs one, else per-field
    // Assigns via `emit_class_aggregate_assigns`.
    // (#705) Stamp the just-emitted ctor statement with its element
    // slot so the scope-exit dtor guard (#696) destroys exactly the
    // completed elements when a later element's ctor throws.
    auto stamp_slot_progress = [&](const IrNode& lvalue) {
        Variable* owner = array_lvalue_owner(lvalue);
        std::size_t flat = 0;
        if (owner && array_lvalue_flat_index(lvalue, flat)
            && !block.children.empty() && block.children.back()) {
            mark_ctor_progress(*block.children.back(), owner, flat);
        }
    };
    IrNodePtr rhs = lower_list_element(elem_ast, elem_type);
    if (!rhs && elem_ast.kind == NodeKind::InitList
        && elem_type
        && elem_type->kind == TypeKind::Struct
        && elem_type->class_def) {
        if (list_init_needs_call(elem_type->class_def, elem_ast)) {
            if (emit_member_ctor_call(block, elem_type->class_def,
                                       *lhs_prefix, elem_ast,
                                       /*check_access=*/true, false, array_storage_)) {
                stamp_slot_progress(*lhs_prefix);
                return;
            }
            rhs = lower_object_in_list(elem_ast, elem_type);
            if (!rhs) {
                if (!elem_ast.children.empty()) {
                    auto refused = make_node(IrKind::ExprStmt, elem_ast);
                    refused->children.push_back(placeholder(
                        elem_ast, "array element: no constructor takes the list"));
                    block.children.push_back(std::move(refused));
                }
                return;
            }
        } else {
            emit_class_aggregate_assigns(block, elem_type->class_def,
                                          *lhs_prefix, elem_ast, nullptr,
                                          false, array_storage_);
            return;
        }
    }
    // #705 — an explicit element spelled as a construction of the
    // element class (`R arr[3] = {R(1), R(2), R(3)};`) initialises
    // its slot DIRECTLY ([dcl.init]/17.6.1 guaranteed elision).
    // Routing it through a materialised temp + bitwise Assign both
    // runs a temp dtor the elided form never has and leaves the
    // slot's scope-exit dtor unguarded — a throwing later element
    // then destroyed never-constructed slots AND temps. A failed
    // ctor pick falls through to the generic temp route below.
    if (elem_type
        && elem_type->kind == TypeKind::Struct
        && elem_type->class_def
        && elem_ast.kind == NodeKind::CallExpr
        && elem_ast.children.size() >= 2
        && elem_ast.children[0]
        && elem_ast.children[1]
        && (elem_ast.children[1]->kind == NodeKind::ArgList
            || elem_ast.children[1]->kind == NodeKind::InitList)) {
        TypePtr ct = lower_type(*elem_ast.children[0]);
        if (ct && ct->kind == TypeKind::Struct
            && ct->class_def == elem_type->class_def
            && emit_member_ctor_call(block, elem_type->class_def,
                                     *lhs_prefix,
                                     *elem_ast.children[1],
                                     /*check_access=*/true, false, array_storage_)) {
            stamp_slot_progress(*lhs_prefix);
            return;
        }
    }
    // #924 — the element still has to BECOME an E. The two arms above
    // recognise an element spelled as a brace list (#597) or as a
    // construction of the element class (#705); a BARE EXPRESSION that
    // needs a converting constructor (`V a[2] = {1, 2};`,
    // `std::string s[2] = {"ab", "c"};`) matched neither and was stored
    // RAW into the `E` slot, so every later read of that element
    // trapped "FieldAccess parent is not a struct value". Same
    // one-sided helper the argument (#516), return (#605), var-decl
    // (#649), assignment (#823) and initializer_list-backing (#801)
    // sites use: it declines a class-typed source, a body-less ctor,
    // and any class whose ctor set has no viable single-argument
    // match, leaving all of those on today's lowering.
    //
    // #1046 — that conversion tail used to run AFTER a bare
    // `to_rvalue`, i.e. entirely outside the ownership funnel, so an
    // element spelled as an LVALUE of the element class (`T a[2] = {x,
    // y}`) was stored as a BITWISE IMAGE: no copy constructor ran, the
    // source object kept owning what the slot held, and the array's
    // scope-exit destructor freed it under the still-live source (a
    // use-after-free the POISON build traps on). `own_converted_
    // aggregate_element` is the same entry #1042 gave the class-member
    // element sites: it converts first and then runs the D2 table with
    // `reg=false`, so a same-class lvalue is copy-constructed, an
    // xvalue is move-constructed, and a prvalue keeps its own result
    // object with its temp registration revoked. It is a pass-through
    // (`to_rvalue`) for every non-class element type, so the scalar and
    // pointer cases below are unchanged.
    if (!rhs)
        rhs = own_converted_aggregate_element(lower_expr(elem_ast),
                                              elem_type, elem_ast, decl);
    if (!rhs) return;
    const IrNode* lhs_slot = lhs_prefix.get();
    auto assign = make_node(IrKind::Assign, src);
    assign->type = elem_type;
    assign->children.push_back(std::move(lhs_prefix));
    assign->children.push_back(std::move(rhs));
    auto stmt = make_node(IrKind::ExprStmt, src);
    stmt->children.push_back(std::move(assign));
    block.children.push_back(std::move(stmt));
    // #3170 — a class element copied, moved or converted here is
    // constructed by this statement, like the two ctor-call routes
    // above: mark its slot, so a later element whose initialisation
    // throws leaves this one to be destroyed and the unreached ones
    // alone ([except.ctor]/3). Unmarked, the whole array was destroyed.
    if (elem_type && elem_type->kind == TypeKind::Struct && lhs_slot)
        stamp_slot_progress(*lhs_slot);
}

const Node& Lowerer::own_synth_node(NodePtr n) {
    // Owned by the MODULE, not by this Lowerer (#1398 (B)): a
    // `Function::ast_back` stamped with one of these is dereferenced
    // by `callable_select::is_deleted_function` from the dump and from
    // the interpreter, long after `lower_to_ir` destroyed the Lowerer.
    // See `Module::synth_ast_nodes`.
    module_->synth_ast_nodes.push_back(std::move(n));
    return *module_->synth_ast_nodes.back();
}

const Node& Lowerer::synth_empty_node(NodeKind kind, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return own_synth_node(std::move(n));
}

bool Lowerer::emit_array_default_ctors(IrNode& block,
                                       const IrNode& base_lvalue,
                                       TypePtr arr_type,
                                       std::size_t first,
                                       const Node& src,
                                       std::size_t linear_base,
                                       bool default_init) {
    if (!arr_type || arr_type->kind != TypeKind::Array) return false;
    TypePtr elem = arr_type->array.elem;
    if (!elem) return false;
    // Only a class element has a constructor to run; a scalar slot is
    // already zero-filled by the VarDecl's `default_value`, which is
    // exactly what value-init asks for. Peel the remaining dimensions
    // first so `E a[2][3];` is recognised off the outer array type.
    TypePtr innermost = elem;
    while (innermost && innermost->kind == TypeKind::Array) {
        innermost = innermost->array.elem;
    }
    if (!innermost
        || innermost->kind != TypeKind::Struct
        || !innermost->class_def)
        return false;
    // An aggregate has no constructor to run, but where the storage build
    // skips its default member initialisers (`array_storage_`)
    // each element is initialised from `{}` like a written clause
    // ([dcl.init.aggr]/5.2). So is one whose empty list runs a constructor of a
    // member that no default constructor of the aggregate runs.
    // Without an initializer it is the default constructor or nothing.
    const bool by_ctor = default_init ? has_default_ctor(innermost->class_def)
                                      : empty_list_runs_ctor(innermost->class_def);
    if (!by_ctor && default_init) return false;
    if (!by_ctor
        && !(array_storage_ == NsdmiMode::CtorOwned && innermost->class_def->nsdmi_ctor_owned)
        && !(array_storage_ == NsdmiMode::None && storage_applies_any_initializer(innermost))
        && !empty_list_builds_elements(innermost->class_def))
        return false;
    const Node& empty_init = synth_empty_node(NodeKind::InitList, src);
    // (#696) The local this element chain belongs to, so each emitted
    // ctor statement can stamp its slot for the scope-exit guard.
    Variable* owner = array_lvalue_owner(base_lvalue);
    const std::size_t stride = array_flat_len(elem);
    bool any = false;
    for (std::size_t k = first; k < arr_type->array.size; ++k) {
        auto subscript = make_node(IrKind::Subscript, src);
        subscript->type = elem;
        subscript->children.push_back(clone_lvalue_ir(base_lvalue, src));
        auto idx = make_node(IrKind::IntConst, src);
        idx->int_value = static_cast<std::int64_t>(k);
        idx->type = module_->types.int_t(::target::IntKind::Int);
        subscript->children.push_back(std::move(idx));
        if (elem->kind == TypeKind::Array) {
            any |= emit_array_default_ctors(block, *subscript, elem, 0, src,
                                            linear_base + k * stride, default_init);
        } else if (!by_ctor) {
            emit_array_assigns(block, empty_init, std::move(subscript), elem, src);
            any = true;
        } else {
            // [class.temporary]/5 — a default argument's temporaries die
            // before the next element is constructed.
            SpanFrame element(*this, block, src);
            if (emit_member_ctor_call(block, elem->class_def,
                                      *subscript, empty_init,
                                      /*check_access=*/true, default_init, array_storage_)) {   // #2956
                any = true;
                if (!block.children.empty() && block.children.back()) {
                    mark_ctor_progress(*block.children.back(), owner,
                                       linear_base + k);
                }
            }
        }
    }
    return any;
}

bool Lowerer::class_is_incomplete(const Class* cls) const {
    auto has_body = [](const Class* c) {
        if (!c || !c->ast_back) return true;   // synthesized — never "incomplete"
        const Node& d = *c->ast_back;
        if (d.kind != NodeKind::ClassDecl) return true;
        for (const auto& ch : d.children) {
            if (ch && ch->kind == NodeKind::ClassBody) return true;
        }
        return false;
    };
    if (has_body(cls)) return false;
    if (cls->name.find('<') != std::string_view::npos) return false;
    // #1037 (A6 of #1049) — the scan below used to compare BARE class
    // names, so a same-named class defined in ANOTHER namespace
    // (`namespace a { struct S; } namespace b { struct S {}; } a::S s;`)
    // counted as a definition — silent in the safe direction (the #1109
    // review's rv-q). `Class::name` is the qualified registry key now,
    // so the scan is exact and that hole is closed; this is the one
    // place where A6 makes a diagnostic FIRE where it stayed silent.
    for (const auto& other : module_->classes) {
        if (!other || other.get() == cls || !has_body(other.get())) continue;
        std::string_view on = other->name;
        if (on == cls->name) return false;
        if (on.size() > cls->name.size()
            && on.compare(0, cls->name.size(), cls->name) == 0
            && on[cls->name.size()] == '<') {
            return false;
        }
    }
    return true;
}

// c4 — the TYPE node of a declaration names a member of a class-template
// specialisation that can NEVER be complete: `X<args>::m` (optionally
// under `typename` / cv) where
//   (a) `X` resolves to a class TEMPLATE (a `template_decl_node`), and no
//       declaration of that name anywhere in the TU — the primary, a
//       partial or an explicit specialisation — has a class body, and no
//       lowered class carries the head name (an instance or an explicit
//       specialisation implies a definition);
//   (b) every template argument is concrete: no NameRef under the
//       argument list is dependent or names a template parameter.
// Returns the spelling of `X<args>` for the message, or null. One-sided:
// any shape it cannot pin (a nested template-id, an alias, a dependent
// argument, a head it cannot resolve) answers null.
//
// c8 (#1735) — the SAME predicate for every declared-type slot: the
// written type is peeled through its declarators first (`*`, `&`, `&&`,
// cv, array bound — none of them changes that NAMING `X<args>::m`
// requires `X<args>` to be complete, [temp.inst]/1-2), and the head may
// be namespace-qualified (`ns::X<args>::m`, which the parser folds as
// `QualifiedName(TemplateId(QualifiedName(ns, X), args), m)`); every
// qualifier component before `X` must be a namespace. The callers are
// every slot that lowers a declared type: a local (`lower_var_decl`),
// a parameter and a return type (`lower_bodies`, at the function's own
// body), a data member of a non-template class (`lower_collect`).
const std::string* Lowerer::undefined_template_member_head(const Node& type_node) {
    const Node* q = &type_node;
    for (;;) {
        if ((q->kind == NodeKind::QualifiedType || q->kind == NodeKind::PointerType
             || q->kind == NodeKind::ReferenceType || q->kind == NodeKind::ArrayType)
            && !q->children.empty() && q->children[0]) {
            q = q->children[0].get();
            continue;
        }
        break;
    }
    if (q->kind != NodeKind::QualifiedName || q->children.size() != 2) return nullptr;
    const Node* tid = q->children[0].get();
    const Node* leaf = q->children[1].get();
    if (!tid || !leaf || tid->kind != NodeKind::TemplateId
        || leaf->kind != NodeKind::NameRef || tid->children.size() != 2) {
        return nullptr;
    }
    const Node* head = tid->children[0].get();
    const Node* args = tid->children[1].get();
    if (!head || !args || args->kind != NodeKind::TemplateArgList) return nullptr;
    const Declaration* d = nullptr;
    if (head->kind == NodeKind::NameRef) {
        d = head->resolved_decl;
    } else if (head->kind == NodeKind::QualifiedName && head->children.size() >= 2) {
        // `ns::X` — every component but the last names a namespace.
        for (std::size_t i = 0; i + 1 < head->children.size(); ++i) {
            const Node* c = head->children[i].get();
            if (!c || c->kind != NodeKind::NameRef || !c->resolved_decl
                || c->resolved_decl->kind != DeclKind::Namespace) {
                return nullptr;
            }
        }
        const Node* last = head->children.back().get();
        if (!last || last->kind != NodeKind::NameRef) return nullptr;
        d = last->resolved_decl ? last->resolved_decl : head->resolved_decl;
    } else {
        return nullptr;
    }
    if (!d || d->kind != DeclKind::Type || !d->template_decl_node) return nullptr;
    // (b) — concrete arguments only.
    bool dependent = false;
    std::vector<const Node*> work{args};
    while (!work.empty() && !dependent) {
        const Node* x = work.back();
        work.pop_back();
        if (x->is_dependent) dependent = true;
        if (x->kind == NodeKind::NameRef
            && (!x->resolved_decl || x->resolved_decl->kind == DeclKind::TemplateParam)) {
            dependent = true;
        }
        for (const auto& c : x->children) if (c) work.push_back(c.get());
    }
    if (dependent) return nullptr;
    // (a) — no definition of any kind behind the head name.
    auto class_has_body = [](const Node* nd) {
        if (!nd) return false;
        if (nd->kind == NodeKind::TemplateDecl) {
            for (const auto& c : nd->children) {
                if (c && c->kind == NodeKind::ClassDecl) { nd = c.get(); break; }
            }
        }
        if (nd->kind != NodeKind::ClassDecl) return false;
        for (const auto& c : nd->children) {
            if (c && c->kind == NodeKind::ClassBody) return true;
        }
        return false;
    };
    const std::string_view name = d->name;
    if (name.empty()) return nullptr;
    auto same_head = [&](std::string_view other) {
        // `ns::Bad<int>` / `Bad<int>` / `Bad` all share the head `Bad`.
        const std::size_t lt = other.find('<');
        if (lt != std::string_view::npos) other = other.substr(0, lt);
        const std::size_t cc = other.rfind("::");
        if (cc != std::string_view::npos) other = other.substr(cc + 2);
        return other == name;
    };
    for (const auto& x : st_.all_decls()) {
        if (!x || !same_head(x->name)) continue;
        if (class_has_body(x->ast_node) || class_has_body(x->template_decl_node)) {
            return nullptr;
        }
    }
    for (const auto& c : module_->classes) {
        // An instance filed off the bare forward declaration is lowered
        // as a bodiless Class (`ast_back` = the ClassDecl with no
        // ClassBody) and proves nothing; any other Class of the head
        // name — one with a body, or a synthesised one — does.
        if (!c || !same_head(c->name)) continue;
        if (c->ast_back && c->ast_back->kind == NodeKind::ClassDecl
            && !class_has_body(c->ast_back)) {
            continue;
        }
        return nullptr;
    }
    auto& slot = undefined_template_spellings_[tid];
    if (slot.empty() && !canonical::spell(*tid, slot, module_->target.info)) {
        slot.assign(name.data(), name.size());
        slot += "<...>";
    }
    return &slot;
}

// Contract in lower_internal.h.
IrNodePtr Lowerer::convert_to_lvalue_of(IrNodePtr init, TypePtr ref_t, const Node& decl,
                                        ConvInit init_ctx, const Node& init_ast, const Node* written) {
    TypePtr it = init ? init->type : nullptr;
    if (it && it->kind == TypeKind::Reference) it = it->pointee;
    if (!it || it->kind != TypeKind::Struct || !it->class_def || init->kind == IrKind::Placeholder
        || !ref_t || ref_t->kind != TypeKind::Reference || !ref_t->pointee
        || init_ast.kind == NodeKind::InitList) return init;
    const Class* const to = ref_t->pointee->kind == TypeKind::Struct ? ref_t->pointee->class_def : nullptr;
    if (to ? to == it->class_def || callable_select::class_is_base_of(to, it->class_def)
                 || callable_select::class_is_base_of(it->class_def, to)
           : !is_scalar_kind(ref_t->pointee)) return init;
    Function* const fn = conversion_to_reference(
        it->class_def, ref_t, written ? written : to ? class_reference_decl_type(decl) : declared_type_node(&decl),
        init_ast, init_ctx, init.get());
    return fn ? call_conversion_to_reference(std::move(init), fn, it->class_def, decl) : std::move(init);
}

// wave-d10 — contract in lower_internal.h.
IrNodePtr Lowerer::convert_for_class_reference(IrNodePtr init, TypePtr ref_t,
                                               const Node& decl,
                                               ConvInit init_ctx,
                                               const Node* init_ast) {
    if (!init || init->kind == IrKind::Placeholder || !init->type || !ref_t
        || ref_t->kind != TypeKind::Reference || !ref_t->pointee
        || ref_t->pointee->kind != TypeKind::Struct
        || !ref_t->pointee->class_def) {
        return init;
    }
    if (!ref_t->ref_is_rvalue
        && declared_reference_constness(class_reference_decl_type(decl))
               != RefConst::Const) {
        return init;
    }
    TypePtr it = init->type;
    if (it->kind == TypeKind::Reference && it->pointee) it = it->pointee;
    Class* to_cls = ref_t->pointee->class_def;
    // #3213 / #1083 / #2438 — [dcl.init.ref]/5.4.1: a NON-class
    // initializer of a reference to a class is converted by copy-
    // initialising a temporary of that class through its converting
    // constructor, and the reference binds the temporary: `const X& r =
    // 3;` with `X(int)`, `const std::string& s = "abc";`. The value was
    // materialised AS the class ("a X value (not an object) stored").
    // The funnel fires only for a non-class argument and a viable
    // non-explicit constructor; anything else keeps the value as it was.
    if (it->kind != TypeKind::Struct && it->kind != TypeKind::Void) {
        maybe_convert_arg_via_ctor(init, ref_t->pointee, decl,
                                   /*bind_reference=*/false,
                                   /*allow_class_arg=*/false, ConvInit::Copy,
                                   init_ast);
        return init;
    }
    if (it->kind != TypeKind::Struct || !it->class_def
        || it->class_def == to_cls
        || callable_select::class_is_base_of(to_cls, it->class_def)
        || callable_select::class_is_base_of(it->class_def, to_cls)) {
        return init;
    }
    Function* conv = nullptr;
    const TypePtr converted = class_reference_conversion_target(
        it->class_def, to_cls, init_ctx == ConvInit::Direct);
    init = apply_user_conversion(std::move(init), converted, decl,
                                 init_ctx, init_ast, /*dst_decl=*/nullptr,
                                 &conv);
    if (!conv && init) {
        maybe_convert_arg_via_ctor(init, ref_t->pointee, decl,
                                   /*bind_reference=*/false,
                                   /*allow_class_arg=*/true, ConvInit::Copy,
                                   init_ast);
    }
    return init;
}

// Contract in lower_internal.h.
const Node& Lowerer::il_object_list(const Node& init, TypePtr il_type) {
    if (init.kind != NodeKind::CallExpr || init.children.size() != 2
        || !init.children[0] || !init.children[1]
        || init.children[1]->kind != NodeKind::InitList
        || !callable_select::is_initializer_list_type(il_type)
        || lower_type(*init.children[0]) != il_type
        || lone_element_is_object_of(*init.children[1], il_type)) {
        return init;
    }
    return *init.children[1];
}

// Contract in lower_internal.h.
void Lowerer::flag_conditional_bound_temps(
        IrNode& init, const std::vector<Variable*>& temps, const Node& src,
        std::unordered_map<Variable*, Variable*>& flags) {
    IrNode* e = &init;
    if (e->kind != IrKind::Ternary || e->children.size() < 3 || !e->children[1]
        || !e->children[2]) {
        for (auto& c : e->children)
            if (c) flag_conditional_bound_temps(*c, temps, src, flags);
        return;
    }
    if (e->children[0]) flag_conditional_bound_temps(*e->children[0], temps, src, flags);
    std::vector<Variable*> of_arm[2];
    for (int k = 0; k < 2; ++k) {
        std::vector<std::pair<const Variable*, const IrNode*>> writers;
        collect_temp_writers(*e->children[k + 1], writers);
        for (Variable* v : temps)
            for (const auto& w : writers)
                if (w.first == v) { of_arm[k].push_back(v); break; }
    }
    // Built in either arm: nothing to tell apart.
    const auto in = [](const std::vector<Variable*>& l, Variable* v) {
        return std::find(l.begin(), l.end(), v) != l.end();
    };
    const auto set = [&](Variable* tmp, bool to) -> IrNodePtr {
        if (in(of_arm[0], tmp) && in(of_arm[1], tmp)) return nullptr;
        Variable*& flag = flags[tmp];
        if (!flag) {
            flag = mint_temp(module_->types.bool_t(), src,
                             SlotPolicy::ConsumerOwns,
                             TempSpec{"__bound_", /*numbered=*/true,
                                      /*is_temp=*/false});
            flag->is_static = tmp->is_static;
            flag->is_thread_local = tmp->is_thread_local;
        }
        auto lhs = make_node(IrKind::VarRef, src);
        lhs->var_ref = flag;
        lhs->type = flag->type;
        auto rhs = make_node(IrKind::BoolConst, src);
        rhs->bool_value = to;
        rhs->type = flag->type;
        auto assign = make_node(IrKind::Assign, src);
        assign->type = flag->type;
        assign->children.push_back(std::move(lhs));
        assign->children.push_back(std::move(rhs));
        auto stmt = make_node(IrKind::ExprStmt, src);
        stmt->children.push_back(std::move(assign));
        return stmt;
    };
    for (int k = 0; k < 2; ++k) {
        IrNodePtr arm = std::move(e->children[k + 1]);
        flag_conditional_bound_temps(*arm, temps, src, flags);
        auto out = make_node(IrKind::ExprBlock, src);
        out->type = arm->type;
        for (int j = 0; j < 2; ++j)
            for (Variable* tmp : of_arm[j])
                if (IrNodePtr s = set(tmp, j == k))
                    out->children.push_back(std::move(s));
        if (out->children.empty()) {
            e->children[k + 1] = std::move(arm);
            continue;
        }
        out->children.push_back(std::move(arm));
        e->children[k + 1] = std::move(out);
    }
}

// Contract in lower_internal.h.
bool Lowerer::lone_element_is_object_of(const Node& list, TypePtr target) {
    if (list.children.size() != 1 || !list.children[0]
        || list.children[0]->kind == NodeKind::InitList
        || list.children[0]->kind == NodeKind::DesignatedInit) {
        return false;
    }
    if (target->kind == TypeKind::Array
        && string_lit_for_array_init(*list.children[0], target))
        return true;   // `{"abc"}`: an lvalue array
    TypePtr t = nullptr;
    {
        // Lowered for its type only: what it registers is dropped (#1012).
        FullExprFrame probe(*this, FrameKind::Speculative);
        const IrNodePtr ir = lower_expr(*list.children[0]);
        t = ir ? ir->type : nullptr;
    }
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    if (!t) return true;
    if (target->kind == TypeKind::Array) return t->kind == TypeKind::Array;
    return t->kind == TypeKind::Struct
        && (!t->class_def || t->class_def == target->class_def
            || callable_select::class_is_base_of(target->class_def,
                                                 t->class_def));
}

// The constructor that builds the object a class prvalue `e` yields: the
// `Construct` itself, or the one the block writes its yielded slot with.
// Null for an aggregate, a call's result, anything else.
static const Function* result_constructor(const IrNode* e) {
    while (e && e->kind == IrKind::Materialize && e->children.size() == 1)
        e = e->children[0].get();
    if (!e) return nullptr;
    if (e->kind == IrKind::Construct) return e->callee;
    if (e->kind != IrKind::ExprBlock || e->children.empty()) return nullptr;
    const IrNode* tail = e->children.back().get();
    while (tail && !tail->children.empty()
           && (tail->kind == IrKind::LValueToRValue
               || (tail->kind == IrKind::UnaryOp && tail->un_op == UnOp::AddrOf)))
        tail = tail->children[0].get();
    if (!tail) return nullptr;
    if (tail->kind != IrKind::VarRef || !tail->var_ref)
        return result_constructor(tail);
    for (const auto& c : e->children) {
        const IrNode* s = c.get();
        if (!s || s->kind != IrKind::ExprStmt || s->children.size() != 1) continue;
        s = s->children[0].get();
        if (!s || !s->callee) continue;
        if (s->kind == IrKind::Construct && s->var_ref == tail->var_ref)
            return s->callee;
        if (s->kind != IrKind::Call || !s->callee->is_constructor
            || s->children.empty() || !s->children[0]) continue;
        const IrNode* self = s->children[0].get();
        if (self->kind == IrKind::UnaryOp && self->un_op == UnOp::AddrOf
            && !self->children.empty() && self->children[0]
            && self->children[0]->kind == IrKind::VarRef
            && self->children[0]->var_ref == tail->var_ref)
            return s->callee;
    }
    return nullptr;
}

// Contract in lower_internal.h.
void Lowerer::refuse_explicit_list_ctor(const IrNode* built, const Node& list) {
    const Function* ctor = list.kind == NodeKind::InitList && constexpr_if_depth_ == 0
        ? result_constructor(built) : nullptr;
    if (!ctor || !ctor->is_explicit || !ctor->owning_class) return;
    const TypePtr t = built->type && built->type->kind == TypeKind::Reference
        ? built->type->pointee : built->type;
    if (!t || t->kind != TypeKind::Struct || t->class_def != ctor->owning_class) return;
    report_lowering_error(diag_loc(list),
                          "the chosen constructor is explicit in copy-list-initialization");
}

// Contract in lower_internal.h.
IrNodePtr Lowerer::reference_list_temporary(const Node& init, TypePtr ref_t,
                                            const Node* decl_type, const Node& decl) {
    if (init.kind != NodeKind::InitList || !ref_t
        || ref_t->kind != TypeKind::Reference || !ref_t->pointee) {
        return nullptr;
    }
    TypePtr referent = ref_t->pointee;
    const bool is_array = referent->kind == TypeKind::Array
                       && referent->array.size > 0;
    if (!is_array
        && (referent->kind != TypeKind::Struct || !referent->class_def)) {
        return nullptr;
    }
    if (!ref_t->ref_is_rvalue
        && declared_reference_constness(decl_type) == RefConst::NonConst) {
        return nullptr;
    }
    if (lone_element_is_object_of(init, referent)) return nullptr;
    if (is_array) return array_list_temporary(init, referent);
    if (!list_init_phase_known(init, referent->class_def)) return nullptr;
    IrNodePtr built = build_brace_list_for_param(init, ref_t);
    // [over.match.list]/1 — the temporary is COPY-list-initialised, for
    // `r{1}` as for `r = {1}`: an explicit constructor takes part in the
    // overload resolution, and choosing it is ill-formed.
    if (const Function* ctor = result_constructor(built.get());
        ctor && ctor->is_explicit && ctor->owning_class == referent->class_def
        && !deleted_call_reported_.count(NodeKey{&decl})) {
        deleted_call_reported_.insert(NodeKey{&decl});
        report_lowering_error(diag_loc(decl),
                              "the chosen constructor is explicit in "
                              "copy-list-initialization of the temporary a "
                              "reference binds");
    }
    return built;
}

// Contract in lower_internal.h.
IrNodePtr Lowerer::array_list_temporary(const Node& list, TypePtr arr_type) {
    Variable* tmp = mint_temp(arr_type, list, SlotPolicy::FullExpr,
                              TempSpec{"__arr_tmp", /*numbered=*/true,
                                       /*is_temp=*/true});
    IrNodePtr built = build_array_list_init(tmp, list, list);
    auto out = make_node(IrKind::ExprBlock, list);
    out->type = arr_type;
    for (auto& c : built->children) out->children.push_back(std::move(c));
    auto vr = make_node(IrKind::VarRef, list);
    vr->var_ref = tmp;
    vr->type = arr_type;
    out->children.push_back(std::move(vr));
    return out;
}

// Contract in lower_internal.h.
IrNodePtr Lowerer::build_aggregate_array_init(Variable* v_ptr, const Node& init_list,
                                              const Node& n) {
    TypePtr element = v_ptr->type;
    while (element && element->kind == TypeKind::Array) element = element->array.elem;
    Class* cls = element && element->kind == TypeKind::Struct ? element->class_def : nullptr;
    if (!cls || !cls->is_aggregate()) return nullptr;
    normalize_brace_elision(init_list, v_ptr->type);
    FullExprFrame tried(*this, FrameKind::Speculative);
    std::size_t clause_pos = 0;
    IrNodePtr value = build_array_value(init_list, clause_pos, v_ptr->type, n, &n);
    const std::function<bool(const IrNode&)> lowered = [&](const IrNode& e) {
        return e.kind != IrKind::Placeholder
            && std::all_of(e.children.begin(), e.children.end(),
                           [&](const IrNodePtr& c) { return !c || lowered(*c); });
    };
    if (!value || !lowered(*value)) {
        tried.drop();
        return nullptr;
    }
    tried.commit();
    auto block = make_node(IrKind::Block, n);
    auto vd = make_node(IrKind::VarDecl, n);
    vd->var_ref = v_ptr;
    vd->children.push_back(std::move(value));
    block->children.push_back(std::move(vd));
    return block;
}

// Contract in lower_internal.h.
IrNodePtr Lowerer::build_array_list_init(Variable* v_ptr, const Node& init_list,
                                         const Node& n) {
    if (IrNodePtr whole = build_aggregate_array_init(v_ptr, init_list, n)) return whole;
    auto block = make_node(IrKind::Block, n);
    // 1. The VarDecl gives us the array's storage, VALUE-initialised
    //    (`bool_value`, #2300 T7b): the elements the list does not
    //    reach are value-initialised ([dcl.init.aggr]/5), i.e. zero
    //    for a scalar element — an array in bytes otherwise starts
    //    uninitialised, as a default-initialised one must.
    auto vd = make_node(IrKind::VarDecl, n);
    vd->var_ref = v_ptr;
    vd->bool_value = true;
    IrNode* vd_raw = vd.get();
    block->children.push_back(std::move(vd));
    // 2. Per-element Assigns: subscript[i] = init_list[i].
    //    Standard rule [dcl.init.aggr]/4: missing trailing
    //    elements value-initialise — `default_value` already
    //    zero-inits all slots, so we only emit assigns for
    //    elements actually present.
    // Build a `Subscript(VarRef(v), k)` lvalue prefix for
    // each top-level element. Nested InitList → recursive
    // subscript chain handled by `emit_array_assigns`.
    auto make_var_ref = [&]() {
        auto vr = make_node(IrKind::VarRef, n);
        vr->var_ref = v_ptr;
        vr->type = v_ptr->type;
        return vr;
    };
    // [dcl.init.aggr]/16 — with brace elision into an element that
    // is itself an array (`int n[3][2] = {1, 2, 3};`).
    // #2383 — brace elision into a CLASS element first restores the
    // braces it elided (`S a[2] = {1, 2, 3, 4}`).
    normalize_brace_elision(init_list, v_ptr->type);
    std::size_t clause_pos = 0;
    // #3173 — this declaration's storage build skips a
    // constructor-owned element class's default member initialisers
    // (`ctor_init_storage` below), so a braced element applies them.
    const NsdmiMode outer_storage = std::exchange(array_storage_, NsdmiMode::CtorOwned);
    const std::size_t reached = emit_array_elements(
        *block, init_list, clause_pos, *make_var_ref(), v_ptr->type, n, 0, &n);
    // The elements the list leaves to `{}`, when they are aggregates: built
    // member by member too, so inside the ladder below.
    TypePtr innermost = v_ptr->type;
    while (innermost && innermost->kind == TypeKind::Array) innermost = innermost->array.elem;
    const bool aggregate_tail =
        innermost && innermost->kind == TypeKind::Struct && innermost->class_def
        && !empty_list_runs_ctor(innermost->class_def)
        && emit_array_default_ctors(*block, *make_var_ref(), v_ptr->type, reached, n);
    array_storage_ = outer_storage;
    // C03 r2 — [except.ctor]/3 + [dcl.init.aggr]: an element built
    // member by member (`P arr[2] = {{T(1), T(2)}, {T(3), T(99)}}`)
    // has no constructor call to mark it complete, so the scope-exit
    // destruction ran over it whole, its never-built members
    // included. The ladder unwinds the inside of the element being
    // built and marks each element complete; of an array in static
    // storage `end_built_elements` asks the marks.
    ladder_aggregate_init(*block, 1, v_ptr, n, /*element_marks=*/true);
    // 3. Elements the brace list did not reach value-initialise.
    //    For a class element that means running its default ctor
    //    once per slot — `E arr[3] = {}` and `E arr[3] = {E(1)}`
    //    both leave the tail to this loop (#629).
    {
        const std::size_t covered = reached;
        const bool ctored = aggregate_tail || emit_array_default_ctors(
            *block, *make_var_ref(), v_ptr->type, covered, n);
        // #787 — the tail elements get a real ctor call, which
        // applies their default member initialisers itself, and
        // the leading ones are overwritten wholesale by the
        // assigns above (a class with a constructor is not an
        // aggregate, so a brace element for it is a complete
        // object, never a member subset). Either way the storage
        // build must not evaluate the initialisers here — and
        // that holds when the list covers EVERY element too, so
        // `emit_array_default_ctors` had nothing left to emit
        // (`S a[3] = {S(), S(), S()}` applied the initializer
        // three times in the temporaries and three more times
        // here). The element class's own flag is the test: an
        // aggregate element (`A a[2] = {{1}}`) never sets it, so
        // its members keep the eager pass that fills the slots
        // the brace list left out.
        if (ctored || array_elem_nsdmi_ctor_owned(v_ptr->type)) {
            vd_raw->ctor_init_storage = true;
        }
    }
    return block;
}

IrNodePtr Lowerer::lower_var_decl(const Node& n) {
    // The final semantic root pass cannot diagnose eagerly materialized
    // template members. Use its same proof under the existing on-use owner.
    if (constexpr_if_depth_ == 0 && n.children.size() >= 3 && n.children[0] && n.children[2])
        if (const char* error = array_initialization_error(*n.children[2], *n.children[0], st_, current_scope_))
            report_lowering_error(diag_loc(*n.children[2]), error);
        else if (const char* chosen = explicit_list_constructor_error(
                     *n.children[2], *n.children[0], /*returned=*/false, st_, current_scope_))
            report_lowering_error(diag_loc(*n.children[2]), chosen);
    if (n.children.size() < 2) return placeholder(n, "var-decl missing parts");
    const Node& name_n = *n.children[1];
    if (name_n.kind != NodeKind::NameRef) {
        return placeholder(n, "var-decl name not NameRef");
    }
    report_instance_binding(n);
    auto v = std::make_unique<Variable>();
    // #3152 — a static local a closure's body named before this
    // declaration was lowered: ADOPT the Variable it made
    // (`lower_named_static_local`), so both name one object. Its storage
    // flags are re-derived from the declaration's own `static` /
    // `thread_local` (`wrap_static_local_once`), like any declaration's.
    if (auto parked = unlowered_static_locals_.find(&n);
        parked != unlowered_static_locals_.end()) {
        v = std::move(parked->second);
        unlowered_static_locals_.erase(parked);
        unlowered_static_users_.erase(&n);
        v->is_static = false;
        v->is_thread_local = false;
    }
    v->name = name_n.text;
    v->type = lower_type(*n.children[0]);
    v->align_req = declared_alignment(n);
    // `int arr[] = {…};` — size-deduced array. `lower_type`
    // returns null for an `ArrayType` without an explicit size
    // child, so we lift the count from the InitList and synthesize
    // an Array type of that size. Without this the local stays
    // typed as `?` and any subscript / element-init lowering bails.
    // `char a[] = "hi";` — same size-deduced shape, but the extent
    // comes from the literal's code units plus its terminating null
    // ([dcl.init.string]/1), not from a brace list. Without this the
    // local stayed typed `?` and every use of it Placeholder'd (#618).
    // #1205 — [dcl.init.string]/1 admits the BRACED spelling too
    // (`char a[] = {"abc"}`), the same single-element wrapper
    // `string_lit_for_array_init` peels for the emitters below. It has
    // to run BEFORE the brace-list block, which would otherwise deduce
    // the extent from the LIST (one element) instead of the literal.
    // Both recoveries — and the no-initialiser one a LOCAL cannot
    // reach but a namespace-scope `extern T a[];` can — are one
    // answer now (`deduced_array_type`, lower_type.cpp), shared with
    // `collect_globals`, which used to have none at all.
    if (!v->type && n.children[0]) {
        v->type = deduced_array_type(
            *n.children[0],
            (n.children.size() >= 3 && n.children[2]) ? n.children[2].get()
                                                      : nullptr);
    }
    // #1109 — an OBJECT of an incomplete class type (`class F; F f;`).
    // Keyed on the TYPE NODE's own Declaration, three gates deep, each
    // one a valid program the previous attempt rejected: (a) a bare
    // name or a qualified name's leaf whose Declaration is a NON-
    // template `ClassDecl` (aliases and template-ids excluded — a
    // class-scope alias through a defaulted template argument resolved
    // to the bare-named PRIMARY, std/chrono's `clock::time_point`);
    // (b) that Declaration lives at namespace / function / non-template
    // class scope — no `TemplateParams` scope up its chain (a member
    // class of a class template declared inside and defined out of
    // line carries no `template_decl_node` of its own); (c) the Class
    // has no body and no other Class of the same head name has one.
    // Reported and lowered on; the error gate stops the run before the
    // interpreter reads the slot.
    if (v->type && v->type->kind == TypeKind::Struct && v->type->class_def
        && n.children[0]) {
        const Node* tn = n.children[0].get();
        if (tn->kind == NodeKind::QualifiedType && !tn->children.empty()
            && tn->children[0]) {
            tn = tn->children[0].get();
        }
        const Declaration* type_decl = nullptr;
        if (tn->kind == NodeKind::NameRef) {
            type_decl = tn->resolved_decl;
        } else if (tn->kind == NodeKind::QualifiedName && !tn->children.empty()
                   && tn->children.back()
                   && tn->children.back()->kind == NodeKind::NameRef) {
            type_decl = tn->children.back()->resolved_decl;
            if (!type_decl) type_decl = tn->resolved_decl;
        }
        // (b) also refuses a MEMBER class of any class: an instance's
        // member-class Declaration lives in the instantiated class scope,
        // whose chain carries no `TemplateParams` scope, so the class
        // scope itself is the signal (one-sided — `Outer::Inner` forward-
        // declared and never defined stays silent).
        bool inside_template = false;
        if (type_decl) {
            if (type_decl->owning_scope
                && type_decl->owning_scope->kind == ScopeKind::Class) {
                inside_template = true;
            }
            for (const Scope* sc = type_decl->owning_scope; sc; sc = sc->parent) {
                if (sc->kind == ScopeKind::TemplateParams) { inside_template = true; break; }
            }
        }
        if (type_decl && !inside_template
            && type_decl->kind == DeclKind::Type
            && !type_decl->template_decl_node && type_decl->ast_node
            && type_decl->ast_node->kind == NodeKind::ClassDecl
            && class_is_incomplete(v->type->class_def)) {
            DiagnosticLocation loc;
            loc.line = n.start_loc.line;
            loc.column = n.start_loc.column;
            std::string msg = "variable '";
            msg.append(name_n.text.data(), name_n.text.size());
            msg += "' has incomplete type '";
            msg.append(v->type->class_def->name.data(),
                       v->type->class_def->name.size());
            msg += "' (declared but never defined in this translation unit)";
            report_lowering_error(loc, std::move(msg));
        }
    }
    // c4 (C6 closeout) — `typename Bad<Box>::type r = c;` in an instance
    // body, where the class template `Bad` is only ever FORWARD-declared:
    // naming a member of `Bad<Box>` requires its implicit instantiation,
    // and the template has no definition to instantiate ([temp.inst]/1-2,
    // clang: "implicit instantiation of undefined template"). The type
    // does not lower, and before this the local stayed untyped and the
    // program RAN on it. Reported through `report_lowering_error`, so a
    // body cpplet materialised eagerly but no conforming compiler would
    // instantiate stays silent unless it is actually reached.
    if (!v->type && n.children[0]) {
        if (const std::string* tid = undefined_template_member_head(*n.children[0])) {
            DiagnosticLocation loc;
            loc.line = n.start_loc.line;
            loc.column = n.start_loc.column;
            report_lowering_error(loc, "implicit instantiation of undefined template '"
                                           + *tid + "'");
        }
    }
    v->start_loc = n.start_loc;
    v->ast_back = &n;
    Variable* v_ptr = v.get();
    current_fn_->locals.push_back(std::move(v));
    if (n.keyword_id == KeywordId::This) this_var_ = v_ptr;   // see `take_explicit_object`

    if (current_scope_) {
        const auto* decls = current_scope_->find_direct(name_n.text);
        if (decls) {
            for (Declaration* d : *decls) {
                if (d->ast_node == &n) {
                    var_map_[d] = v_ptr;
                    // #3152 — reachable from a lambda's body too.
                    if (d->is_static_local) static_local_vars_[&n] = v_ptr;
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
    //
    // An EMPTY parenthesised initializer is value-initialisation too
    // ([dcl.init.general]: "if the initializer is `()`, the object
    // is value-initialized"). The parser never folds `T x();` — that is a
    // function declaration — so the only empty `ParenExpr` here is a
    // pack expansion that expanded to nothing: `T tmp(static_cast<Args&&>(
    // args)...);` with an empty `Args`, as `vector` / `deque::emplace` of
    // a default-constructed element spells it. It takes the empty-brace
    // route below, whose result for an empty list is the same
    // value-initialisation ([dcl.init.list]/3.5), and the generic emission
    // reads it as the absent initializer `{}` lowers to.
    const bool empty_paren_init = n.children.size() >= 3 && n.children[2]
        && n.children[2]->kind == NodeKind::ParenExpr
        && n.children[2]->children.empty();
    // `T w({a, b});` is `T w{a, b};`.
    const Node* const braced = n.children.size() >= 3 && n.children[2] && v_ptr->type
            && v_ptr->type->kind == TypeKind::Struct
        ? &initializer_of(v_ptr->type->class_def, *n.children[2]) : nullptr;
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && braced
        && (braced->kind == NodeKind::InitList || empty_paren_init)) {
        // Empty brace `A a{}` — value-init. If the class has a
        // user-declared default ctor, call it; otherwise leave
        // the default-init VarDecl alone (storage already zeroed
        // via `default_value`).
        // Without a default constructor the list goes to an
        // `initializer_list` one ([over.match.list]/1).
        if (braced->children.empty()) {
            Class* il_cls = nullptr;
            if (Function* ctor = select_il_ctor(v_ptr->type->class_def, *braced,
                                                /*arg_types=*/nullptr, il_cls)) {
                if (auto block = build_il_ctor_call_block(
                        n, v_ptr, *braced, ctor, il_cls)) {
                    register_with_frame(v_ptr);
                    return block;
                }
            }
            const bool by_elements = empty_list_builds_elements(v_ptr->type->class_def);
            if (auto block = by_elements ? nullptr
                                         : build_class_ctor_call_block(n, v_ptr, *braced)) {
                register_with_frame(v_ptr);
                return block;
            }
            // An aggregate with a member such a list runs a constructor of.
            if ((by_elements || !class_needs_ctor_call(v_ptr->type->class_def, 0))
                && v_ptr->type->class_def->is_aggregate()
                && omitted_element_needs_init(v_ptr->type)) {
                if (auto block = build_declared_aggregate_init(n, v_ptr, *braced)) {
                    register_with_frame(v_ptr);
                    return block;
                }
            }
            // Fall through to the generic VarDecl emission below.
        }
    }
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Struct
        && v_ptr->type->class_def
        && braced
        && braced->kind == NodeKind::InitList
        && !braced->children.empty()) {
        // `Pair p{Pair{3,4}}` — a single-element InitList whose
        // element is already of the variable's struct type is
        // copy-initialisation, not aggregate init. Without this
        // guard we'd try to assign the Pair element to field 0
        // (an int) and silently produce wrong IR. Probe the
        // element by lowering it: its type is the most reliable
        // signal we have. If it matches the variable's class, this
        // is copy-init from a same-class operand.
        bool copy_init_single = false;
        const Node& il = *braced;
        IrNodePtr probe;
        if (il.children.size() == 1 && il.children[0]) {
            probe = lower_expr(*il.children[0]);
            if (probe && probe->type
                && probe->type->kind == TypeKind::Struct
                && probe->type->class_def == v_ptr->type->class_def) {
                copy_init_single = true;
            }
        }
        if (copy_init_single) {
            // #469 — `S b{a}` is direct-init from a same-class
            // operand: the copy/move ctor must run, not a bitwise
            // image of `a`. #1050 B5 — the probe above IS the lowered
            // operand; the funnel classifies it (a glvalue → the
            // copy/move ctor `Construct`ed straight into `b`; a
            // prvalue `S b{S(1)}` → its result slot retargeted at
            // `b`, #662; no callable ctor → a Placeholder) and
            // DECLINES a class not passed by address, which keeps the
            // bitwise fallback below exactly as before. Lowered once:
            // the old route re-lowered the operand through
            // `build_class_ctor_call_block`, leaving the probe's own
            // registered temps to a destructor nothing constructed
            // (#1012's shape).
            const IrNode* probe_node = probe.get();
            OwnedValue owned =
                own_declared_object(std::move(probe), v_ptr,
                                    il.children[0]->kind == NodeKind::InitList ? il : *il.children[0]);
            // #2995 — a class not passed by address declines with the
            // node as its VALUE; the funnel's one way to decline with a
            // NEW node is the object a constructor template built (`M
            // f{t}` with `template<class T> M(T&&)`), which the bitwise
            // fallback below would drop for an image of `t`.
            if (owned.decision() == OwnDecision::Declined
                && callable_select::class_declares_ctor_template(
                    v_ptr->type->class_def)) {
                IrNodePtr built = owned.release();
                if (built && built.get() != probe_node) {
                    auto vd = make_node(IrKind::VarDecl, n);
                    vd->var_ref = v_ptr;
                    vd->children.push_back(to_rvalue(std::move(built)));
                    register_with_frame(v_ptr);
                    return vd;
                }
            } else if (owned.decision() != OwnDecision::Declined) {
                auto vd = make_node(IrKind::VarDecl, n);
                vd->var_ref = v_ptr;
                // [except.ctor]/2 — the object exists only once its
                // constructor COMPLETED: the same progress mark the
                // ctor-call route stamped on its `ExprStmt(Call ctor)`
                // (#696), now on the VarDecl whose initializer is the
                // `Construct` (B5 review: a throwing copy ctor left a
                // guarded dtor unarmed — `~S` ran on a never-built `c`).
                if (owned.decision() != OwnDecision::Refused) {
                    mark_ctor_progress(*vd, v_ptr, 0);
                }
                vd->children.push_back(to_rvalue(owned.release()));
                register_with_frame(v_ptr);
                return vd;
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
                if (callable_select::is_initializer_list_type(v_ptr->type)) {
                    if (auto block = build_il_var_init_block(
                            n, v_ptr, *braced)) {
                        register_with_frame(v_ptr);
                        return block;
                    }
                }
            }
            // [over.match.list]/1: for brace-init, a ctor taking
            // a single `initializer_list<E>` is preferred over
            // per-element matching. Build the IL value (backing
            // array + struct holding {begin_, size_}) and emit a
            // single-arg ctor call.
            //
            // #860 — through the SHARED predicate. This site used
            // to call `pick_il_constructor` bare, i.e. it matched
            // the ctor's shape and never asked whether the brace
            // elements can become an E, so `std::string a{"abc"}`
            // built an `initializer_list<char>` holding one
            // `const char*` (size 1, garbage contents) while the
            // expression spelling `std::string{"abc"}` — checked
            // since #853 — correctly reached
            // `basic_string(const CharT*)`. The two spellings of
            // one initialisation disagreed; now both ask
            // `select_il_ctor`, which also probes the elements for
            // this site (nothing here has lowered them yet).
            {
                Class* il_cls = nullptr;
                if (Function* ctor =
                        select_il_ctor(v_ptr->type->class_def,
                                       *braced,
                                       /*arg_types=*/nullptr, il_cls)) {
                    if (auto block = build_il_ctor_call_block(
                            n, v_ptr, *braced, ctor, il_cls)) {
                        register_with_frame(v_ptr);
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
                    n, v_ptr, *braced)) {
                register_with_frame(v_ptr);
                return block;
            }
            if (auto block =
                    build_declared_aggregate_init(n, v_ptr, *braced)) {
                register_with_frame(v_ptr);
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
        // P0960 (C++20) — when NO constructor matches, direct-init
        // with parentheses falls back to AGGREGATE initialisation:
        // `S s(1, 2.0)` on a ctor-less `struct S { int a; double b; }`
        // means exactly what `S s{1, 2.0}` means (#604). Route the
        // arg holder into the very same block builder the brace form
        // uses — its children already are the element list.
        // Narrowing is permitted here (unlike braces) and brace
        // elision is not, but neither distinction is observable in
        // the assigns this emits. The one shape that must NOT take
        // this route is a single argument of the class's own type:
        // that is a copy, not a one-element aggregate. A DERIVED
        // class's argument reaches the block builder, whose
        // `list_init_whole_object` copies the whole base (#2300 T7d-2a
        // review r2: `Counted k(cb)` stored `cb` into `Counted::v`).
        // It normally
        // binds the implicit copy ctor above, so this only guards
        // the residue.
        auto paren_aggregate = [&](const Node& args_holder) -> IrNodePtr {
            std::size_t live = 0;
            const Node* only = nullptr;
            for (const auto& c : args_holder.children) {
                if (!c) continue;
                ++live;
                only = c.get();
            }
            const Class* converting_src = nullptr;
            if (live == 1 && only) {
                IrNodePtr probe = lower_expr(*only);
                TypePtr t = probe ? probe->type : nullptr;
                while (t && t->kind == TypeKind::Reference) t = t->pointee;
                if (t && t->kind == TypeKind::Struct
                    && t->class_def == v_ptr->type->class_def) {
                    return nullptr;
                }
                if (t && t->kind == TypeKind::Struct && t->class_def) {
                    converting_src = t->class_def;
                }
            }
            // #2160 r2 — P0960 is for an AGGREGATE only
            // ([dcl.init.general]/16.6.2.2); the `new T(…)` and
            // namespace-scope twins already gate on the class's own
            // verdict. A class with a DECLARED constructor none of
            // which was chosen (two equally good ones, or none viable)
            // is a miss: storing the arguments into its fields ran no
            // constructor at all (`X1 x(s)` with `X1(long)` + `X1(int)`
            // tied → `Assign X1.k (Call operator int)`). Loud; a class
            // the verdict pass never reached keeps the old route.
            // One-sided: only for the family whose candidates the one
            // pick decides — a single argument of a class that has a
            // conversion function to a scalar (own, inherited, or a
            // template). A ctor pick can also miss on a DECOY instance
            // (`ns::RI<It>` with an unresolved `It` parameter,
            // member_type_infer_alias_decoy_instance), where this
            // route is what runs the program right today.
            bool scalar_converting = false;
            if (converting_src) {
                {
                    // Every scalar result converts to `bool` (a pointer
                    // too), so asking the one pick for `bool` asks "is
                    // there any scalar conversion function at all".
                    const callable_select::ScalarConversionPick sp =
                        callable_select::pick_scalar_conversion(
                            module_->target.info,
                            converting_src, module_->types.bool_t(),
                            /*allow_explicit=*/true, /*src_const=*/false);
                    scalar_converting = sp.fn || sp.ambiguous
                        || callable_select::class_declares_conversion_template(
                               converting_src);
                }
            }
            if (Class* vc = v_ptr->type->class_def;
                scalar_converting
                && vc->aggregate_verdict
                    == static_cast<signed char>(
                           semantics::AggregateVerdict::DeclaredCtor)) {
                if (!deleted_call_reported_.count(NodeKey{&n})) {
                    deleted_call_reported_.insert(NodeKey{&n});
                    std::string msg =
                        "no matching constructor for initialisation of '";
                    msg.append(vc->name.data(), vc->name.size());
                    msg += "': none is viable, or several are equally "
                           "good, and a class with a declared constructor "
                           "is not an aggregate";
                    report_lowering_error(diag_loc(n), std::move(msg));
                }
                return nullptr;
            }
            IrNodePtr built = build_declared_aggregate_init(n, v_ptr, args_holder);
            if (built) keep_paren_bound_temps_short(*built, v_ptr);
            return built;
        };
        // ArgList nested inside ParenGroup — `A a(8, 9)`.
        if (init->kind == NodeKind::ParenGroup
            && !init->children.empty()
            && init->children[0]
            && init->children[0]->kind == NodeKind::ArgList) {
            if (auto block = build_class_ctor_call_block(n, v_ptr, *init->children[0])) {
                register_with_frame(v_ptr);
                return block;
            }
            if (auto block = paren_aggregate(*init->children[0])) {
                register_with_frame(v_ptr);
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
            if (auto block = build_class_ctor_call_block(n, v_ptr, *init)) {
                register_with_frame(v_ptr);
                return block;
            }
            if (auto block = paren_aggregate(*init)) {
                register_with_frame(v_ptr);
                return block;
            }
        }
    }
    // String-literal init of a character array: `char a[] = "hi";` /
    // `char a[7] = "hi";`. [dcl.init.string]/1 copies the literal's
    // code units INTO the array — it is not a pointer store. Storing
    // the `StringConst` straight into an array-typed slot left the
    // storage holding a pointer value, so `a[1]` trapped "Subscript
    // base isn't an array value" (#618). Desugar to the same
    // per-element Assign block the brace-list path builds; the tail
    // (the null terminator and any slots past the literal) is already
    // zero from `default_value`.
    const Node* decl_str_lit =
        (n.children.size() >= 3 && n.children[2])
            ? string_lit_for_array_init(*n.children[2], v_ptr->type)
            : nullptr;
    if (decl_str_lit) {
        const Node& lit = *decl_str_lit;
        auto block = make_node(IrKind::Block, n);
        auto vd = make_node(IrKind::VarDecl, n);
        vd->var_ref = v_ptr;
        block->children.push_back(std::move(vd));
        auto vr = make_node(IrKind::VarRef, n);
        vr->var_ref = v_ptr;
        vr->type = v_ptr->type;
        emit_string_lit_array_init(*block, lit, *vr, v_ptr->type, n);
        return block;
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
        auto block = build_array_list_init(v_ptr, *n.children[2], n);
        // This path returns early, so it also owns the scope-exit
        // registration the generic tail would otherwise do.
        if (array_element_needs_dtor_call(v_ptr->type)
            && !block_locals_.empty()) {
            register_with_frame(v_ptr);
        }
        return block;
    }

    if (n.children.size() == 2) report_invalid_default_init(n, v_ptr->type, current_fn_, true);
    // Default-init for array-of-class locals with no initializer:
    // `E arr[3];`. [dcl.init]/general default-initialises each
    // element, i.e. the element class's default ctor runs once per
    // slot; without this the storage was merely zero-filled and the
    // class invariant never established (#629). Mirrors the
    // single-object CB-116 path below.
    if (v_ptr->type
        && v_ptr->type->kind == TypeKind::Array
        && n.children.size() == 2) {
        auto block = make_node(IrKind::Block, n);
        auto vd = make_node(IrKind::VarDecl, n);
        vd->var_ref = v_ptr;
        IrNode* vd_raw = vd.get();
        block->children.push_back(std::move(vd));
        auto base = make_node(IrKind::VarRef, n);
        base->var_ref = v_ptr;
        base->type = v_ptr->type;
        if (emit_array_default_ctors(*block, *base, v_ptr->type, 0, n, 0, /*default_init=*/true)) {
            // #787/#704 — every element gets a real ctor call below,
            // so the storage build must not initialise the elements
            // itself (the ctor prologue owns the NSDMIs).
            vd_raw->ctor_init_storage = true;
            if (array_element_needs_dtor_call(v_ptr->type)
                && !block_locals_.empty()) {
                register_with_frame(v_ptr);
            }
            return block;
        }
        // No class element to construct — fall through to the plain
        // VarDecl emission so the IR shape stays unchanged.
        report_invalid_default_init(n, v_ptr->type, current_fn_, false);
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
        if (auto block = build_class_ctor_call_block(
                n, v_ptr, synth_empty_node(NodeKind::InitList, n))) {
            register_with_frame(v_ptr);
            return block;
        }
        report_invalid_default_init(n, v_ptr->type, current_fn_, false);
    }
    // CB-126 (`T q = name;`), CB-188 (`T t = ref_call();`) and CB-187
    // (`T t = static_cast<T&&>(x);`) used to be three AST-shape-keyed
    // copy-init legs here, each with its own `pick_constructor` +
    // `build_class_ctor_call_block`. #1050 B5 — they are the funnel's
    // Glvalue row now (`own_declared_object`, at the tail of this
    // function): any same-class glvalue initializer, whatever its AST
    // spelling, is copy/move-constructed into the variable, with the
    // value category read off the operand AST the way every other
    // consumer reads it.

    // #1971 — the CB-146 (literal / #801 `nullptr`) copy-init reroute
    // that stood here was one of five hand-written answers, each keyed
    // on ONE AST spelling, to the question [dcl.init]/17.6.3 answers by
    // TYPE: is the initializer an object of the declared class, or must
    // a converting constructor run? It is answered once now, after the
    // initializer is lowered, by the NON-class arm next to the #649
    // class arm at the tail of this function (`T t = e;` with a typed
    // non-class `e` goes to `convert_arg_via_ctor`, the argument route's
    // converting-ctor funnel). The #856 (`&X`), CB-183.d (lambda) and
    // #807 (`U{…}` / `U(…)`) reroutes below went the same way: a pointer
    // operand takes the non-class arm, a closure or an unrelated class
    // prvalue the #649 / #516 class arm. CB-183.a (a NAME) stays for now
    // — see its note.
    // #1971 — this is the ONE shape reroute left: with it disabled,
    // tests/std/functional/function_alias_param_types and
    // function_self_assign trap (a NAME whose declared type is another
    // `std::function` spelling reaches a converting ctor TEMPLATE here
    // that the #649 class arm at the tail does not). Folding it into
    // the type route needs that class arm to answer the same question.
    //
    // CB-183.a — copy-init `T t = expr;` where `expr` is a NameRef
    // resolving to a DIFFERENT-typed entity (function name, non-class
    // variable, enumerator). Route through the ctor picker so a
    // converting templated ctor like `function<R(Args...)>(F)` fires
    // instead of stuffing the raw FuncAddr / int into the class
    // slot. Restricted to non-class sources so the CB-126 same-class
    // forwarding path (which uses copy/move semantics) keeps owning
    // `T s = other_T;` shapes.
    //
    // #847 — the name may equally be QUALIFIED. A SCOPED ENUMERATOR
    // can only be spelled that way (`Col::green`), so
    // `std::variant<Col, long> v = Col::red;` never reached this
    // reroute: the raw enum value landed in the variant's slot and the
    // first member read trapped "FieldAccess parent is not a struct
    // value". The pin for a qualified name may sit on the
    // QualifiedName node or on its trailing segment.
    const Node* init_name_ast =
        (v_ptr->type
         && v_ptr->type->kind == TypeKind::Struct
         && v_ptr->type->class_def
         && n.children.size() >= 3
         && n.children[2]
         && (n.children[2]->kind == NodeKind::NameRef
             || n.children[2]->kind == NodeKind::QualifiedName))
            ? n.children[2].get()
            : nullptr;
    const Declaration* init_name_decl = nullptr;
    if (init_name_ast) {
        init_name_decl = init_name_ast->resolved_decl;
        if (!init_name_decl
            && init_name_ast->kind == NodeKind::QualifiedName) {
            for (std::size_t i = init_name_ast->children.size(); i > 0; --i) {
                const Node* seg = init_name_ast->children[i - 1].get();
                if (!seg) continue;
                init_name_decl = seg->resolved_decl;
                break;
            }
        }
    }
    if (init_name_decl) {
        const Declaration* src = init_name_decl;
        const bool src_is_class_typed =
            (src->kind == DeclKind::Variable
             && src->ast_node
             && !src->ast_node->children.empty()
             && src->ast_node->children[0]
             && src->ast_node->children[0]->kind == NodeKind::NameRef
             && src->ast_node->children[0]->resolved_decl
             && src->ast_node->children[0]->resolved_decl
                  == v_ptr->type->class_def->ast_back->resolved_decl);
        // #1050 B5 — a source of the SAME class, or of a class derived
        // from it, is the funnel's (the tail of this function): the
        // deleted CB-126 leg used to take those before this one, and
        // the AST test above misses a plain `struct S` whose type node
        // carries no `resolved_decl`. Read the variable's IR type, as
        // CB-126 did.
        bool src_is_same_or_derived = false;
        if (src->kind == DeclKind::Variable) {
            if (auto it = var_map_.find(src); it != var_map_.end()
                && it->second && it->second->type) {
                TypePtr st = it->second->type;
                if (st->kind == TypeKind::Reference) st = st->pointee;
                if (st && st->kind == TypeKind::Struct && st->class_def) {
                    std::vector<std::size_t> path;
                    bool ambiguous = false;
                    src_is_same_or_derived =
                        st->class_def == v_ptr->type->class_def
                        || path_to_subobject(st->class_def,
                                             v_ptr->type->class_def, path,
                                             ambiguous);
                }
            }
        }
        if (!src_is_class_typed && !src_is_same_or_derived
            && (src->kind == DeclKind::Function
                || src->kind == DeclKind::Variable
                || src->kind == DeclKind::Enumerator)) {
            auto holder = std::make_unique<Node>();
            holder->kind = NodeKind::ArgList;
            holder->start_loc = n.start_loc;
            holder->end_loc = n.end_loc;
            holder->children.push_back(deep_copy(*n.children[2]));
            const Node& args_holder = own_synth_node(std::move(holder));
            // #1071 — COPY-initialisation (`T t = e;`): `explicit` ctors are
            // not candidates ([over.match.copy]/1) and the ctor-template
            // rescue runs on the filtered miss, exactly as the argument
            // route does through `convert_arg_via_ctor`.
            if (auto block = build_class_ctor_call_block(n, v_ptr,
                                                          args_holder,
                                                          ConvInit::Copy)) {
                register_with_frame(v_ptr);
                return block;
            }
        }
    }
    auto out = make_node(IrKind::VarDecl, n);
    out->var_ref = v_ptr;
    // #1283 C2 (b) — the first of the four DECLARATION routes. `is_ref`
    // below reads "this is a reference" off `v_ptr->type`; with C2's
    // honest null in place of the old `(Reference ?)` half-type that
    // answers "no", and the initializer would be COPIED into a slot
    // that is supposed to BIND (`AddrOf` -> `LValueToRValue`, silently).
    // A reference is bound or refused: the bit comes from the declared
    // type's AST node, and an unlowered one refuses here, before any of
    // the conversion machinery below runs on a target type that does
    // not exist.
    IrNodePtr unlowered_ref = refuse_unlowered_reference_type(
        *this, n.children[0].get(), v_ptr->type, n);
    // [conv.lval]/3.1: reading a `std::nullptr_t` gives a null pointer, also
    // where nothing initialised it (#2515).
    if (n.children.size() == 2
        && callable_select::stores_nullptr_t(v_ptr->type, n.children[0].get()))
        out->bool_value = true;
    if (unlowered_ref) {
        out->children.push_back(std::move(unlowered_ref));
    } else if (n.children.size() >= 3 && n.children[2]) {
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
        const Node* il_list = il_leaf && il_leaf->text == "initializer_list"
            ? &il_object_list(init_ast, v_ptr->type) : &init_ast;
        const bool il_var = il_leaf
            && il_leaf->text == "initializer_list"
            && il_list->kind == NodeKind::InitList
            && il_list->children.size() >= 1;
        if (il_var
            && v_ptr->type
            && v_ptr->type->kind == TypeKind::Struct
            && v_ptr->type->class_def) {
            if (auto block = build_il_var_init_block(
                    n, v_ptr, *il_list)) {
                register_with_frame(v_ptr);
                return block;
            }
        }
        if (!il_var) {
            // #690 — the declared type is the [over.over] target, so
            // an overloaded function name used as the initializer
            // (`int (*p)(double) = f;`) narrows to one candidate.
            IrNodePtr init;
            if (!empty_paren_init) {   // `()`: value-initialised, as `{}`
                TargetTypeScope tts(*this, v_ptr->type);
                init = reference_list_temporary(init_ast, v_ptr->type,
                                                class_reference_decl_type(n), n);
                if (!init) init = lower_expr(*n.children[2]);
            }
            if (IrNodePtr fp = closure_to_fn_ptr_arg(init, v_ptr->type, init_ast)) {
                init = std::move(fp);
            }
            // User-defined conversion from the init's class type to
            // the variable's type — class → primitive (CB-54, with
            // the pointer arm for CB-196's `operator T*()` on
            // `atomic<T*>`) and class → other class type (CB-159,
            // chrono's `year_month_day → sys_days`). Same helper
            // runs at the by-value argument site in
            // `lower_call_args`, so `f(ymd)` converts like
            // `sys_days d = ymd;` does.
            // #1069 — which INITIALISATION this declarator is decides
            // whether an `explicit` conversion function is in the
            // candidate set ([over.match.conv]/1). The AST spells the
            // three forms apart at this one child: `T x(e)` leaves a
            // `ParenExpr`, `T x{e}` an `InitList` — both
            // DIRECT-initialisation, where explicit is a candidate —
            // while `T x = e;` hands the initialiser over bare, and
            // that is copy-initialisation, where it is not. The parser
            // stores `T x = (e);` without the parentheses
            // (`take_copy_initializer`).
            const NodeKind init_kind = n.children[2]->kind;
            const ConvInit vd_ctx =
                (init_kind == NodeKind::ParenExpr
                 || init_kind == NodeKind::InitList)
                    ? ConvInit::Direct : ConvInit::Copy;
            // #2933 — `const int& r = {w};` binds a temporary
            // list-initialised from `w` ([dcl.init.list]/3.10), never the
            // lvalue `W::operator int&()` returns.
            if (!list_init_ref_via_temporary(init, *n.children[2],
                                             v_ptr->type,
                                             spelled_decl_type(&n))) {
                init = convert_to_lvalue_of(std::move(init), v_ptr->type, n, vd_ctx, *n.children[2]);
                init = apply_user_conversion(std::move(init),
                                             v_ptr->type, n, vd_ctx,
                                             n.children[2].get(),
                                             /*dst_decl=*/&n);
            }
            const bool is_ref = v_ptr->type
                && v_ptr->type->kind == TypeKind::Reference;
            // #2934 — a reference to a SCALAR initialised from a class
            // object binds to what the class's conversion function
            // yields ([dcl.init.ref]/5.1.2: the lvalue `operator const
            // int&()` returns; /5.3.2: the materialised result of
            // `operator int()`), never to the object itself — the
            // argument funnel's #2160 step (`pass_arg`), here at a
            // declaration. Before it `const int& r = c;` aliased `c`
            // read as an `int`, so a volatile or const source with no
            // viable function was never refused either.
            if (is_ref && init && init->type && v_ptr->type->pointee
                && is_scalar_kind(v_ptr->type->pointee)) {
                TypePtr it = init->type;
                if (it->kind == TypeKind::Reference && it->pointee) {
                    it = it->pointee;
                }
                if (it->kind == TypeKind::Struct && it->class_def) {
                    // wave-d10 — a POINTER referent's declared pointee
                    // cv picks between `operator const int*&()` and
                    // `operator int*&()`, one IR type
                    // (`pick_class_scalar_conversion`).
                    init = apply_user_conversion(
                        std::move(init), v_ptr->type->pointee, n, vd_ctx,
                        n.children[2].get(),
                        /*dst_decl=*/&n);
                }
            }
            // wave-d10 — and a reference to an unrelated CLASS.
            if (is_ref) {
                init = convert_for_class_reference(std::move(init),
                                                   v_ptr->type, n, vd_ctx,
                                                   n.children[2].get());
            }
            // #649 — copy-init from a class PRVALUE of an unrelated
            // class (`B b = A(41);`). `apply_user_conversion` above
            // only covers the source-side direction (a conversion
            // OPERATOR on A); the target-side converting ctor `B(A)`
            // had no site at all here, so the A value was dropped
            // bitwise into b's slot. Same-layout classes read back
            // silently wrong, different-layout ones trapped in
            // "FieldAccess index out of range". Route through the
            // very helper the argument (#516) and return (#605) sites
            // use — it declines same-class (a copy), base/derived
            // pairs (slicing, handled just below), and any ctor whose
            // parameter doesn't actually name the source's class.
            // The non-class arms of the helper (int / pointer / array
            // → class) are the `else` leg right below (#1971).
            //
            // #1391 — the pick needs the operand's VALUE CATEGORY. A
            // bare `Struct` probe is `pick_constructor`'s spelling of
            // "this argument is an LVALUE" (#592), and this leg handed
            // it one unconditionally: `Box b = static_cast<M&&>(m);`
            // and `std::optional<M> c = std::move(m);` — copy-init of
            // one class from an XVALUE of an unrelated one — scored
            // `Box(const M&)` / `optional(const M&)` and, when the only
            // converting ctor takes `M&&` (or when `M` is move-only, so
            // the copy has no callable member ctor), found NOTHING and
            // left the `M` image in the class slot. The first member
            // read then trapped "FieldAccess parent is not a struct
            // value" — or, for `optional<M>`, the destructor read the
            // payload through the wrong image. #1381 threaded the same
            // datum into the RETURN route; the difference is where it
            // comes from. There is no [class.copy.elision]/3 rvalue
            // promotion here — this is an ordinary copy-initialisation
            // — so the category is the operand's OWN, read by
            // `ctor_pick_arg_type`, the #526/#592/#648/#1129
            // classifier this very route already asks at every other
            // ctor pick (it carries the const veto, so `static_cast<
            // const M&&>(m)` stays lvalue-ranked and copies, and a
            // plain NAME stays an lvalue and copies).
            //
            // #1391 (second half) — and the source may be a class
            // GLVALUE carried as a REFERENCE, which this gate excluded
            // outright. `static_cast<M&&>(m)` lowers to the marked
            // `AddrOf` typed `M&&` (lower_expr's NamedCast arm) and
            // `std::move(m)` to a `M&&`-returning call, so `Box b =
            // static_cast<M&&>(m);` never even asked for a converting
            // ctor: the ADDRESS was stored bitwise into `b`'s slot.
            // `convert_arg_via_ctor`'s own #516 Reference arm is
            // written for exactly this operand and keeps every
            // one-sidedness this leg relies on — it declines the same
            // class (a copy), declines a source DERIVED from the target
            // (the #650 peel and `slice_to_base_subobject` just below
            // still own that slice; a BASE source converts, #2930), and
            // declines any ctor whose parameter does not name the
            // source's class.
            const bool init_is_class_glvalue =
                init && init->type
                && init->type->kind == TypeKind::Reference
                && init->type->pointee
                && init->type->pointee->kind == TypeKind::Struct;
            if (!is_ref && init && init->type
                && (init->type->kind == TypeKind::Struct
                    || init_is_class_glvalue)) {
                InitCategory vd_cat = InitCategory::AsWritten;
                TypePtr promoted =
                    ctor_pick_arg_type(*n.children[2], init->type,
                                       member_proof_of(init.get(), *n.children[2]));
                if (promoted && promoted->kind == TypeKind::Reference
                    && promoted->ref_is_rvalue) {
                    vd_cat = InitCategory::Rvalue;
                } else if (promoted && promoted->kind == TypeKind::Struct
                           && init->type->kind == TypeKind::Reference) {
                    // The classifier looked THROUGH the reference: an
                    // lvalue-referenced source (`static_cast<M&>(x)`)
                    // or a CONST rvalue, neither of which may rank as
                    // the xvalue its Reference type otherwise spells.
                    vd_cat = InitCategory::Lvalue;
                }
                // #1401 — and the DEDUCTION SOURCE is the initialiser,
                // not the declarator. `convert_arg_via_ctor`'s #776
                // ctor-TEMPLATE rescue deduces against `arg_ast ? *arg_ast
                // : src`, and this leg was the one caller still passing
                // nullptr, so `src` — the VarDecl NODE — reached
                // `try_instantiate_ctor_template` as the sole synthesized
                // argument. `infer_type` on a VarDecl yields nothing a
                // parameter can deduce from, so `deduce_template_args`
                // failed and NO ctor was picked: `TBox t = static_cast<M&&
                // >(m);` with `template<class U> TBox(U&&)` left the `M`
                // image in `t`'s slot and never ran the ctor body (the
                // value read back right only by layout luck). The CALL
                // route (#1086) and the RETURN route already hand the
                // argument EXPRESSION here; `n.children[2]` is this
                // declarator's initialiser — the same node `vd_ctx` and
                // `ctor_pick_arg_type` just above already read — so the
                // three routes now deduce from the same datum. `src`
                // stays `n` for every location and diagnostic.
                const bool converted = maybe_convert_arg_via_ctor(
                    init, v_ptr->type, n,
                    /*bind_reference=*/false,
                    /*allow_class_arg=*/true,
                    ConvInit::Copy,
                    /*arg_ast=*/n.children[2].get(),
                    vd_cat);
                // #2067 — the class half of #1977: copy-initialisation
                // of `T` from a class `S` that is neither `T` nor
                // derived from `T` ([dcl.init]/17.6.3) needs a
                // user-defined conversion — a converting constructor of
                // `T` (just tried, templates included) or a conversion
                // function of `S` (`apply_user_conversion` above). When
                // neither exists the program is ILL-FORMED, and the old
                // lowering stored the `S` image bitwise in `T`'s slot:
                // `std::unique_ptr<D> d2 = std::move(b);` (B* does not
                // convert to D*) left two owners of one pointer and a
                // double delete, SILENTLY. Loud now, at the declaration.
                // Same one-sidedness as the non-class arm below: copy-
                // initialisation only (a ParenExpr / InitList is not
                // this route), and a derived → base pair is the slicing
                // `slice_to_base_subobject` owns. Deliberately NARROW —
                // diagnosed only where cpplet has provably examined the
                // whole candidate set: two instances of ONE class
                // template whose destination declares a constructor
                // template taking an instance of its own template
                // (`unique_ptr(unique_ptr<U, E>&&)`, `W(W<U>&&)`), none
                // of which was viable (a failed constraint, an lvalue
                // for `&&`). Everything else keeps the old store,
                // because std/ itself still leans on it: a destination
                // with no cross-instance ctor is an INCOMPLETE header
                // today (std/optional has no `optional(optional<U>&&)`;
                // the bitwise image of a same-layout instance reads back
                // right), and two UNRELATED classes include std/list's
                // own `operator==` / `<=>`, which copy-initialise a
                // `__list_iterator<T>` from a const list's
                // `__list_const_iterator<T>` (w101, to be filed). One
                // registry identity (`Class::name`) under two `Class*`
                // is ONE type (the #1024 decoy family), never diagnosed.
                // The candidate set is the selector's own
                // (`ctor_templates_callable_with(c, 1)` — the ctor
                // templates a one-argument call can reach, every later
                // parameter defaulted): `shared_ptr`'s two-parameter
                // aliasing ctor `shared_ptr(const shared_ptr<U>&,
                // element_type*)` is NOT one, so `shared_ptr<B> sb =
                // make_shared<D>()` (no converting ctor in std/memory
                // yet) keeps the old store (w101 review R1).
                if (!converted && vd_ctx == ConvInit::Copy
                    && init_kind != NodeKind::ParenExpr
                    && init && init->type && v_ptr->type
                    && v_ptr->type->kind == TypeKind::Struct
                    && v_ptr->type->class_def) {
                    TypePtr src_t = init->type;
                    if (src_t->kind == TypeKind::Reference) {
                        src_t = src_t->pointee;
                    }
                    Class* dst_cls = v_ptr->type->class_def;
                    Class* src_cls = src_t && src_t->kind == TypeKind::Struct
                        ? src_t->class_def : nullptr;
                    if (failed_cross_instance_conversion_is_provable(src_cls, dst_cls)) {
                        std::string why =
                            "no viable constructor for copy-initialization "
                            "of ";
                        why.append(dst_cls->name.data(), dst_cls->name.size());
                        why += " from ";
                        why += spell_ir_type_for_reason(src_t);
                        // Once per declaration: the ctor route may
                        // already have diagnosed it (#1071's
                        // explicit-only pick shares this set).
                        if (!deleted_call_reported_.count(NodeKey{&n})) {
                            deleted_call_reported_.insert(NodeKey{&n});
                            DiagnosticLocation loc;
                            loc.line = n.start_loc.line;
                            loc.column = n.start_loc.column;
                            report_lowering_error(loc, why);
                        }
                        init = placeholder(n, why);
                    }
                }
            } else if (!is_ref && init && init->type
                       && vd_ctx == ConvInit::Copy
                       && init_kind != NodeKind::ParenExpr
                       && v_ptr->type
                       && v_ptr->type->kind == TypeKind::Struct
                       && v_ptr->type->class_def
                       && init->type->kind != TypeKind::Struct
                       && !init_is_class_glvalue) {
                // #1971 — copy-init of a CLASS from a NON-class operand
                // (`SV a = ps[0];`, `= *p`, `= h.p`, `= c ? p : "x"`,
                // `= f()` returning `const char*`, `optional<int> o =
                // g()`). [dcl.init]/17.6.3: the destination is a class
                // and the initializer's type is not that class (nor
                // derived from it — a non-class type never is), so the
                // user-defined conversion sequences of [over.match.copy]
                // — the NON-explicit converting constructors of `T` —
                // decide. The question is answered by the LOWERED
                // operand's TYPE, which every expression form carries,
                // where five reroutes before it (CB-146 literal, CB-183.a
                // name, #856 `&X`, CB-183.d lambda, #807 `U{…}`) each
                // answered it for one AST spelling and everything else
                // (a subscript, a deref, a member, a conditional, a
                // plain call) dropped the raw scalar into the class
                // slot SILENTLY — the `driver` rung's
                // src/driver/command_line.cpp:64 `std::string_view a =
                // argv_in[i];`. The route is the argument route's own
                // converting-ctor funnel (`convert_arg_via_ctor`: the
                // same `pick_constructor_by_types` over `T`'s ctors, the
                // #776 ctor-template rescue, the #1062 explicit-only
                // diagnosis, `pass_arg` for the argument); its result is
                // a class prvalue whose slot `own_declared_object` below
                // retargets at the variable, exactly as `T t = T(e);`.
                // One-sided: an UNTYPED operand never reaches here (the
                // gate needs `init->type`; C6 reports it), a ParenExpr /
                // InitList is not this copy-init.
                //
                // #1977 / #1983 r2 — and when no ctor of `T` accepts
                // the operand the program is ILL-FORMED ([dcl.init]/
                // 17.6.3: no user-defined conversion sequence exists).
                // The old lowering stored the raw scalar / address in
                // the class slot and ran NO constructor — silently: a
                // FuncAddr whose type stopped matching the converting
                // ctor template's parameter (`W w = &M::b;`) lowered to
                // `(VarDecl w (FuncAddr))` and trapped at the first
                // member read. Loud now, at the declaration.
                const TypePtr src_t = init->type;
                if (!maybe_convert_arg_via_ctor(
                        init, v_ptr->type, n,
                        /*bind_reference=*/false,
                        /*allow_class_arg=*/false,
                        ConvInit::Copy,
                        /*arg_ast=*/n.children[2].get())
                    && init && init->type
                    && init->type->kind != TypeKind::Struct) {
                    std::string why =
                        "no viable constructor for copy-initialization "
                        "of ";
                    why.append(v_ptr->type->class_def->name.data(),
                               v_ptr->type->class_def->name.size());
                    why += " from ";
                    why += spell_ir_type_for_reason(src_t);
                    init = placeholder(n, why);
                }
            }
            // #650 — `B val = static_cast<B&>(d);`. The reference-cast
            // lowering (lower_expr's NamedCast branch) yields a MARKED
            // AddrOf of the derived lvalue: a `B&` that designates the
            // whole `D`. That is the deliberate by-reference convention
            // — the parent Value keeps its `D` type so member access and
            // virtual dispatch remap static→dynamic through it — but
            // copy-INITIALISING a value from it is the one context where
            // it is wrong: the interp's KVarBind derefs the reference and
            // relabels the whole `D` payload as a `B`, so `val` reads
            // back all zeros. Peel the synthetic wrap (the same
            // `int_value == 1` marker the binary-op operand path uses,
            // CB-207) so `slice_to_base_subobject` just below sees the
            // `D` lvalue and narrows to the real base subobject —
            // producing the identical IR the no-cast form `B val = d;`
            // already produces. Deliberately gated on the source class
            // actually deriving from the target: an unrelated or
            // same-class cast keeps its current lowering untouched.
            if (!is_ref && init && v_ptr->type
                && v_ptr->type->kind == TypeKind::Struct
                && v_ptr->type->class_def
                && init->kind == IrKind::UnaryOp
                && init->un_op == UnOp::AddrOf
                && init->int_value == 1
                && init->children.size() == 1 && init->children[0]
                && init->children[0]->type
                && init->children[0]->type->kind == TypeKind::Struct
                && init->children[0]->type->class_def
                && init->children[0]->type->class_def
                       != v_ptr->type->class_def) {
                std::vector<std::size_t> base_path;
                bool base_ambiguous = false;
                if (path_to_subobject(init->children[0]->type->class_def,
                                      v_ptr->type->class_def, base_path,
                                      base_ambiguous)
                    && !base_ambiguous && !base_path.empty()) {
                    hoist_child(init, 0);
                }
            }
            // #475 — `B b = d;` with `d` a `D`: narrow to the base
            // subobject so the local holds a real `B`, not a `D`
            // Value relabelled `B`. Reference locals bind the whole
            // object and are remapped at access time instead.
            // wave-d10 — unless the derived glvalue selects a constructor
            // taking it as what it is (`B(const D&)`, a template): the
            // funnel below constructs from it unsliced.
            if (!is_ref
                && !(init
                     && derived_glvalue_selects_other_ctor(
                         *init, v_ptr->type, *n.children[2],
                         /*peeled_ref_t=*/nullptr, InitCategory::AsWritten,
                         /*copy_init=*/vd_ctx == ConvInit::Copy,
                         /*const_xvalue_cat=*/false))) {
                // wave-d11 — a derived PRVALUE too, materialised, where
                // the base is copied bitwise (`TB tb = tmk();` runs ~TD).
                slice_to_base_subobject(
                    init, v_ptr->type, n,
                    init && derived_prvalue_slices_to_base(
                                *init, v_ptr->type, *n.children[2],
                                /*copy_init=*/vd_ctx == ConvInit::Copy));
            }
            // #1050 B5 — the declared object goes through THE funnel.
            // What used to be two legs here — the #1000 both-arms-
            // lvalue conditional (`own_aggregate_element` into a slot
            // of its own, then the #662 retarget) and the #662
            // guaranteed elision (`T t = <class prvalue>;` retargeted
            // at `t`, the temp's registration revoked) — plus the
            // three AST-shape copy-init legs deleted above is one
            // `own_into(.., ConsumerKind::VarDeclInit, SlotPolicy::
            // ElidedInto, into = t)`: a prvalue's result slot is
            // retargeted at `t`; a glvalue (a name, a member, a
            // reference-returning call, a peeled `static_cast<T&&>`,
            // a glvalue conditional) is copy/move-constructed straight
            // INTO `t` — `Construct ctor(var_ref = t)`, the same node
            // #662's elision already gives `T t = T(1);`; an alias
            // image is copied; a class whose ctor cannot run is a
            // Placeholder; a class not passed by address DECLINES and
            // takes the `to_rvalue` tail below, where the binding's
            // bitwise store IS its copy. Entered on the
            // `ClassAnswer::Yes` half only (C5's rule).
            // Entered for a typed class value (`Yes`) OR a prvalue that
            // names a result slot of its own whatever its node's type
            // says — the elision reads the slot, not the type; inside,
            // an untyped value that elides nothing declines back here.
            if (!is_ref && init
                && v_ptr->type
                && v_ptr->type->kind == TypeKind::Struct
                && v_ptr->type->class_def
                && n.children.size() >= 3 && n.children[2]
                && (class_of_operand(*init).answer == ClassAnswer::Yes
                    || prvalue_result_slot(*init) != nullptr)) {
                OwnedValue owned =
                    own_declared_object(std::move(init), v_ptr,
                                        *n.children[2]);
                // [except.ctor]/2 — see the #469 leg above: a
                // constructed OR elided initializer runs a constructor
                // into `v`; the VarDecl carries the progress mark and
                // the interpreter records completion after the bind
                // (`KCtorProgress` on a VarDecl). Declined (a bitwise
                // store) and Refused (a Placeholder) run no ctor.
                if (owned.decision() == OwnDecision::Constructed
                    || owned.decision() == OwnDecision::Elided) {
                    mark_ctor_progress(*out, v_ptr, 0);
                }
                init = owned.release();
            }
            if (is_ref) {
                out->children.push_back(
                    bind_ref(std::move(init), v_ptr->type, n,
                             RefBind::Initialise, declared_type_node(&n),
                             // #2889 — `T& r(e);` is direct-initialisation;
                             // `T& r{e}` is not, for a referent the element
                             // is not reference-related to (bind_ref's
                             // `init_ctx`, [dcl.init.list]/3.11).
                             init_kind == NodeKind::ParenExpr
                                 ? ConvInit::Direct : ConvInit::Copy,
                             n.children[2].get()));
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
        && ((v_ptr->type->kind == TypeKind::Struct
             && v_ptr->type->class_def)
            || (v_ptr->type->kind == TypeKind::Array
                && array_element_needs_dtor_call(v_ptr->type)))
        && !block_locals_.empty()) {
        register_with_frame(v_ptr);
    }
    return out;
}

// What is wrong with `auto [<names>] = <an object of type `type`>;`, or "" (#2677): each element has one
// name, no element is a member of an anonymous union, and each is accessible as a member of `cls` ([dcl.struct.bind]).
// `slots`: the elements, fields of `holder`, which is `cls` or a base of it.
std::string Lowerer::decomposition_fault(const Node& bracket, TypePtr type, const Class* cls, const Class* holder,
                                         const std::vector<std::size_t>& slots) {
    std::size_t names = 0;
    for (const auto& c : bracket.children) {
        if (!c || c->kind == NodeKind::TokenPunct) continue;
        if (c->kind != NodeKind::NameRef || c->is_pack) return "";
        ++names;
    }
    const auto count = [&](std::size_t elements) {
        return elements == names ? std::string()
            : (cls ? "class type '" + std::string(cls->name) + "'" : "'" + type_name(type) + "'") + ": it has "
                  + std::to_string(elements) + (elements == 1 ? " element, and " : " elements, and ") + std::to_string(names)
                  + (names == 1 ? " name is given" : " names are given");
    };
    if (class_is_lambda_closure(cls)) return "a closure object";
    if (!cls) return type && type->kind == TypeKind::Array && type->array.size ? count(type->array.size) : "";
    if (holder->incomplete || !holder->flattened || holder->fields.size() != holder->field_origin.size()) return "";
    const Scope* const body = cls->ast_back ? st_.scope_for(cls->ast_back) : nullptr;
    const Scope* const members = holder->ast_back ? st_.scope_for(holder->ast_back) : nullptr;
    const Declaration* const naming = body ? body->owning_decl : nullptr;
    const Declaration* const owner = members ? members->owning_decl : nullptr;
    for (const std::size_t k : slots) {
        const Field& field = holder->fields[k];
        const std::string whole = "class type '" + std::string(cls->name) + "': ";
        if (field.anon_anchor) return whole + "it has an anonymous union or struct";
        const auto* const declared = naming && owner ? members->find_direct(field.name) : nullptr;
        if (declared && declared->size() == 1 && access_scope()
            && member_provably_inaccessible(*naming, *owner, *declared->front(), access_scope(), /*through_object=*/true))
            return whole + "its member '" + std::string(field.name) + "' is inaccessible here";
    }
    return count(slots.size());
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
    // #826 — peel the Reference wrapper off the initialiser's IR
    // type before classifying it. A reference-RETURNING expression
    // (`*it` through a class iterator's `T& operator*()`, `f()`
    // returning `T&`, `m[k]` through `T& operator[]`) lowers to a
    // Call whose `type` is the callee's declared `Reference(T)`
    // (lower_operators.cpp's class-operator arm sets
    // `call->type = target->return_type`), so the raw type is
    // `Reference(Struct)`, not `Struct`, and the decomposition used
    // to bail out to a Placeholder — the whole `for (auto& [k, v] :
    // c)` shape over any container with a class iterator. Only the
    // classification and `__sb`'s declared type need the peel: the
    // reference-typed value itself is exactly what `bind_ref` wants
    // (its "reference-valued rvalue carries a Value* already" arm,
    // lower_internal.h) and what `to_rvalue` reads through
    // (`is_ref_call`). Loop, since a peel can in principle expose
    // another Reference layer.
    while (src_type->kind == TypeKind::Reference && src_type->pointee) {
        src_type = src_type->pointee;
    }
    // `auto [a, b] = "x";` names the elements of the array that the literal is (#2517).
    if (const TypePtr literal = string_literal_array_type(init_ir.get())) src_type = literal;
    // Resolve the source's class (for aggregate decomposition)
    // or its element type (for array decomposition).
    Class* src_class = nullptr;
    TypePtr array_elem = nullptr;
    std::uint32_t array_size = 0;
    bool array_copy = false;
    if (src_type->kind == TypeKind::Struct) {
        src_class = src_type->class_def;
    } else if (src_type->kind == TypeKind::Array) {
        array_elem = src_type->array.elem;
        array_size = src_type->array.size;
        // Arrays aren't value-copyable in cpplet's runtime model
        // (`to_rvalue` decays them to pointers). Force the
        // hidden `__sb` to bind by reference so its storage
        // stays array-shaped and Subscript indexes through it
        // directly. Without a ref-qualifier the bindings name the
        // elements of a COPY ([dcl.struct.bind]/1: "each element is
        // copy-initialized ... from the corresponding element"), built
        // element-wise below — a class element by its copy constructor
        // and an array element element-wise in turn (#3168: both used
        // to alias the source).
        array_copy = !wants_ref && array_elem
            && array_elem->kind != TypeKind::Void;
        wants_ref = true;
    } else {
        return placeholder(n, "structured-binding: source isn't a "
                               "class aggregate or built-in array");
    }

    auto wrap_block = make_node(IrKind::Block, n);

    // Build the hidden `__sb` local.
    // The hidden `__sb` is an INTERNAL alias for the source storage,
    // not a user-visible reference: whether the declaration said
    // `auto&` or `auto&&`, the binding aliases the same object, so
    // this is an lvalue reference to storage in both cases.
    //
    // Be clear about what that means: the `&&` the parser stamps on a
    // structured binding's ReferenceType is dropped HERE and nothing
    // downstream reads it — `register_structured_binding` folds the
    // qualifier to a bool (`has_ref`) and emits UNSTAMPED per-binding
    // `synthesized_type`s, and `desugar_tuple_like_bindings` does the
    // same. So `auto&& [a, b]` and `auto& [a, b]` are indistinguishable
    // from here on. That is not currently observable (the two forms
    // alias the same object and the interpreter is form-agnostic), but
    // it WILL be the moment `decltype` on a binding is made correct —
    // at which point the fix belongs in the binding's own type, not
    // here.
    // #1050 B8 — one minter. The hidden `__sb` is the DECLARED object
    // of [dcl.struct.bind]/1, not a full-expression temporary, so
    // `is_temp` stays false and the conditional registration below (a
    // class object gets its scope-exit dtor) is left as it is.
    Variable* sb_ptr = mint_temp(
        wants_ref ? module_->types.reference_to(src_type, RefKind::LValue)
                  : src_type,
        n, SlotPolicy::ConsumerOwns,
        TempSpec{"__sb_", /*numbered=*/true, /*is_temp=*/false});
    // Stack-class temps get their dtor run at scope exit — same
    // path the regular `lower_var_decl` walks for class locals.
    if (!wants_ref
        && sb_ptr->type
        && sb_ptr->type->kind == TypeKind::Struct
        && sb_ptr->type->class_def
        && !block_locals_.empty()) {
        register_with_frame(sb_ptr);
    }

    // `VarDecl(__sb) = bind/copy of init`.
    auto sb_decl = make_node(IrKind::VarDecl, n);
    sb_decl->var_ref = sb_ptr;
    // #3168 — the category the copied elements of `auto [a, b] = arr;`
    // are read in: an element of an xvalue array (`std::move(arr)`,
    // `make().arr`, [expr.ref]/6 proven on the lowered initializer) is
    // an xvalue and is MOVED, a const one copied; the element-wise
    // copies below read `__sb`, whose own shape says lvalue.
    InitCategory array_elem_cat = InitCategory::AsWritten;
    if (array_copy && init_ir && init_ir->kind != IrKind::Placeholder) {
        const value_category::MemberProof proof = member_proof_of(init_ir.get(), init_ast);
        if (!value_category::is_lvalue_expr_shape(init_ast, proof)) {
            array_elem_cat = argument_is_const(init_ast, proof)
                ? InitCategory::ConstRvalue : InitCategory::Rvalue;
        }
    }
    if (wants_ref) {
        sb_decl->children.push_back(
            bind_ref(std::move(init_ir), sb_ptr->type, n, RefBind::Initialise,
                     /*structured binding's hidden object: a deduced
                       `auto&`, no spelled type*/ nullptr));
        // #3141 — `__sb_N` is the reference; the frame the
        // StructuredBindingDecl arm of `lower_stmt` opened destroys the
        // temporaries it does not bind.
        if (!block_locals_.empty())
            mark_temps_the_reference_does_not_bind(
                sb_decl->children.back().get(), block_locals_.back());
        // #3168 — the by-value form over an array: `__sb_N` is only the
        // internal reference the element-wise copy below reads through,
        // and `e` is that COPY, so no reference binds the initializer
        // and every temporary of it (the whole `make()` of `make().arr`)
        // dies at the end of the declaration, after the copy — as for
        // the class form below.
        if (array_copy && !block_locals_.empty()
            && !type_may_hold_binding(src_type)) {
            for (Variable* v : block_locals_.back())
                if (v && v->is_temp && !v->lives_with_declaration)
                    v->discarded_operand_temp = true;
        }
    } else {
        // #1048 — the by-value form `auto [a, b] = s;` declares a real
        // OBJECT ([dcl.struct.bind]/1: "a variable with a unique name
        // `e` is introduced" and copy-initialised from the
        // initializer), and the bindings then name its subobjects. The
        // old `to_rvalue(init)` made `__sb` a bitwise IMAGE of a live
        // source: no copy constructor ran, `s` kept owning what `__sb`
        // held, and both destructors freed it (double free / use-after-
        // free under `CPPLET_HEAP_POISON=1`). Route the hidden object's
        // initialiser through the SAME D2 funnel a plain `auto h = s;`
        // takes — `own_aggregate_element` is the copy/move-into-a-slot
        // core, and `elide_prvalue_into` is [dcl.init]/16.6.1 for the
        // `auto [a, b] = f();` prvalue form (one constructor, no
        // temporary). A non-class source, or a class copied bitwise,
        // passes through as the plain rvalue it was.
        init_ir = own_aggregate_element(std::move(init_ir), src_type,
                                        init_ast);
        if (init_ir && init_ir->kind != IrKind::Placeholder
            && src_type->kind == TypeKind::Struct
            && src_type->class_def) {
            std::vector<Variable*> elided;
            elide_prvalue_into(*init_ir, sb_ptr, elided);
            // One registration per temp (#1012): the shared revoker,
            // not a third copy of lower_var_decl's erase loop.
            for (Variable* e : elided) unregister_temp(e);
        }
        sb_decl->children.push_back(std::move(init_ir));
        // d15 (#3141's residue) — no reference is bound here: `e` is an
        // object copy-initialised from the initializer, so EVERY
        // temporary of it dies at the end of the declaration
        // ([class.temporary]/4), as in a plain `P p = mk(S(5));` — an
        // argument (`auto [a, b] = mk(S(5));`), an operand (`P{S(6).v,
        // 2}`), a discarded comma operand. The frame the
        // StructuredBindingDecl arm of `lower_stmt` opened destroys a
        // temporary marked so; `__sb_N` is no temporary and stays with
        // the block. Unless `e` may itself hold a binding
        // [class.temporary]/6 extends (a reference member bound to a
        // temporary of the initializer): the previous rule, every
        // temporary kept.
        if (!block_locals_.empty() && !type_may_hold_binding(src_type)) {
            for (Variable* v : block_locals_.back())
                if (v && v->is_temp && !v->lives_with_declaration)
                    v->discarded_operand_temp = true;
        }
    }
    wrap_block->children.push_back(std::move(sb_decl));
    if (array_copy) {
        // The declared object `e` of `auto [a, b] = arr;`: an array of
        // its own, its elements copy-initialised from `__sb`'s (now the
        // reference to the source), and the bindings name ITS elements.
        Variable* copy = mint_temp(src_type, n, SlotPolicy::ConsumerOwns,
                                   TempSpec{"__sb_", /*numbered=*/true,
                                            /*is_temp=*/false});
        auto cdecl = make_node(IrKind::VarDecl, n);
        cdecl->var_ref = copy;
        wrap_block->children.push_back(std::move(cdecl));
        auto index = [&](std::uint32_t i) {
            auto idx = make_node(IrKind::IntConst, n);
            idx->type = module_->types.int_t(::target::IntKind::Int);
            idx->int_value = static_cast<std::int64_t>(i);
            return idx;
        };
        // The element of `v` (`copy` or `__sb`) at `path`, one index per
        // array dimension.
        auto place = [&](Variable* v, const std::vector<std::uint32_t>& path) {
            auto ref = make_node(IrKind::VarRef, n);
            ref->var_ref = v;
            ref->type = src_type;
            IrNodePtr cur = std::move(ref);
            TypePtr t = src_type;
            for (std::uint32_t i : path) {
                t = t->array.elem;
                auto sub = make_node(IrKind::Subscript, n);
                sub->type = t;
                sub->children.push_back(std::move(cur));
                sub->children.push_back(index(i));
                cur = std::move(sub);
            }
            return cur;
        };
        // #3168 — each scalar element is copied; a class element is
        // copy- or move-initialised through the ownership funnel (its
        // copy constructor runs on an lvalue source's element, its move
        // constructor on an xvalue's — `array_elem_cat` above); an
        // element that is itself an array is copied element-wise
        // ([dcl.init]/17.5 applied to each element).
        //
        // #3170 — each class element's statement marks its slot
        // constructed (`mark_ctor_progress`, row-major flat index — the
        // one `emit_array_dtor_calls` guards `e`'s destruction with), so
        // a copy that throws midway destroys only the elements already
        // built, last first ([except.ctor]/3), never the one whose copy
        // threw or those after it.
        std::vector<std::uint32_t> path;
        std::size_t flat = 0;
        std::function<void(TypePtr)> copy_elements = [&](TypePtr t) {
            if (t && t->kind == TypeKind::Array) {
                for (std::uint32_t i = 0; i < t->array.size; ++i) {
                    path.push_back(i);
                    copy_elements(t->array.elem);
                    path.pop_back();
                }
                return;
            }
            const std::size_t slot = flat++;
            const bool is_class = t && t->kind == TypeKind::Struct;
            IrNodePtr rhs;
            if (is_class) {
                OwnedValue owned = own_into(place(sb_ptr, path), t, init_ast,
                                            ConsumerKind::AggregateElement,
                                            SlotPolicy::ConsumerOwns,
                                            array_elem_cat);
                rhs = owned.as_value(*this, init_ast);
            } else {
                rhs = to_rvalue(place(sb_ptr, path));
            }
            if (!rhs) return;
            auto assign = make_node(IrKind::Assign, n);
            assign->type = t;
            assign->children.push_back(place(copy, path));
            assign->children.push_back(std::move(rhs));
            auto stmt = make_node(IrKind::ExprStmt, n);
            stmt->children.push_back(std::move(assign));
            if (is_class) mark_ctor_progress(*stmt, copy, slot);
            wrap_block->children.push_back(std::move(stmt));
        };
        copy_elements(src_type);
        // The copy is the declared object `e`: an array of class type is
        // destroyed element-wise at block exit, last element first.
        if (array_element_needs_dtor_call(src_type)) register_with_frame(copy);
        sb_ptr = copy;
    }

    // For class sources, locate the own-field slots in the
    // class's complete layout — bindings address each in order.
    // `field_origin` is meant to be parallel to `fields` but a
    // partially-materialised template instance can have a
    // shorter `field_origin` vector; bound the iteration to the
    // shorter of the two so the indexed access stays safe.
    //
    // #2589 — [dcl.struct.bind]/5: those are E's own members or ALL the
    // members of ONE unambiguous base (`struct D : B {};` binds B's).
    // Which class that is, is the semantic layer's one answer
    // (`structured_binding_member_class`, lookup.h — the same one the
    // per-binding types were computed from); a hierarchy that splits
    // the members over two classes, holds them in two subobjects, or
    // reaches them through an inaccessible base is ill-formed, and is
    // diagnosed here rather than bound to whichever members are E's.
    std::vector<std::size_t> own_slots;
    Class* holder_class = src_class;
    std::vector<std::size_t> holder_path;
    if (src_class) {
        Class* holder = src_class;
        const Scope* e_scope =
            src_class->ast_back ? st_.scope_for(src_class->ast_back)
                                : nullptr;
        const Declaration* e_decl = e_scope ? e_scope->owning_decl : nullptr;
        if (e_decl) {
            const StructuredBindingMemberClass mc =
                structured_binding_member_class(e_decl);
            const std::string e_name(src_class->name);
            if (mc.verdict == StructuredBindingMemberClass::Split) {
                report_lowering_error(diag_loc(n),
                    "cannot decompose class type '" + e_name
                    + "': its non-static data members are not all members"
                      " of the same class ([dcl.struct.bind]/5)");
                return placeholder(n, "structured-binding: members split"
                                      " over classes");
            }
            if (mc.verdict == StructuredBindingMemberClass::Ambiguous) {
                report_lowering_error(diag_loc(n),
                    "cannot decompose class type '" + e_name
                    + "': the base class whose members it would name is"
                      " ambiguous ([dcl.struct.bind]/5)");
                return placeholder(n, "structured-binding: ambiguous"
                                      " base");
            }
            if (mc.verdict == StructuredBindingMemberClass::Found && mc.cls
                && mc.cls != e_decl) {
                if (base_access_provably_invalid(e_decl, mc.cls,
                                                 current_scope_)) {
                    report_lowering_error(diag_loc(n),
                        "cannot decompose class type '" + e_name
                        + "': the base class that declares its members is"
                          " inaccessible ([dcl.struct.bind]/5)");
                    return placeholder(n, "structured-binding:"
                                          " inaccessible base");
                }
                auto it = mc.cls->ast_node
                              ? class_ast_to_ir_.find(
                                    NodeKey{mc.cls->ast_node})
                              : class_ast_to_ir_.end();
                if (it == class_ast_to_ir_.end() || !it->second) {
                    return placeholder(n, "structured-binding: the base"
                                          " class declaring the members"
                                          " was not lowered");
                }
                holder = it->second;
            }
        }
        // A base is a NESTED subobject slot in this IR, so the members
        // are reached through the path to it (`D.B` then `B.a`), the
        // same path a qualified member access walks.
        if (holder != src_class) {
            bool ambig = false;
            if (!path_to_subobject(src_class, holder, holder_path, ambig)) {
                return placeholder(n, "structured-binding: no unique path"
                                      " to the base class declaring the"
                                      " members");
            }
        }
        const std::size_t n_pair =
            std::min(holder->fields.size(), holder->field_origin.size());
        for (std::size_t k = 0; k < n_pair; ++k) {
            // `int : 3;` is no member ([class.bit]/2).
            if (holder->field_origin[k] == holder && !holder->fields[k].bit_unnamed) {
                own_slots.push_back(k);
            }
        }
        holder_class = holder;
    }
    if (const std::string fault = decomposition_fault(bracket, src_type, src_class, holder_class, own_slots);
        !fault.empty()) {
        report_lowering_error(diag_loc(n), "cannot decompose " + fault + " ([dcl.struct.bind])");
        return placeholder(n, "structured-binding: ill-formed");
    }

    // Iterate binding names and emit a reference-typed local per
    // position. Each binding's Declaration carries the field's
    // type via `synthesized_type` (set by scope-builder).
    std::size_t bind_idx = 0;
    for (const auto& c : bracket.children) {
        if (!c || c->kind != NodeKind::NameRef) continue;
        // Find the binding's Declaration in scope so we can
        // register the IR Variable in `var_map_` keyed by it.
        const Declaration* decl = nullptr;
        if (current_scope_) {
            const auto* hit = current_scope_->find_direct(c->text);
            if (hit) {
                for (Declaration* d : *hit) {
                    if (d->ast_node == &n) { decl = d; break; }
                }
            }
        }
        // A coroutine's flattened block leaves its statements in the block
        // around it, whose scope does not hold the names.
        if (!decl && c->resolved_decl && c->resolved_decl->ast_node == &n)
            decl = c->resolved_decl;
        // Element type comes from the source: own-field type for
        // class, element type for array.
        TypePtr elem_type = nullptr;
        if (src_class) {
            if (bind_idx < own_slots.size()) {
                elem_type = holder_class->fields[own_slots[bind_idx]].type;
            }
        } else if (array_elem) {
            if (bind_idx < array_size) elem_type = array_elem;
        }
        if (!elem_type) {
            ++bind_idx;
            continue;
        }
        // #2300 T7c — a binding to a BIT-FIELD names the member itself:
        // no reference variable (a reference cannot carry a bit range);
        // its uses lower to `__sb.member` (`bitfield_binding_map_`).
        if (src_class && bind_idx < own_slots.size()
            && holder_class->fields[own_slots[bind_idx]].bit_width > 0) {
            if (decl) {
                BitFieldBinding b;
                b.sb = sb_ptr;
                b.sb_type = sb_ptr->type;
                if (b.sb_type && b.sb_type->kind == TypeKind::Reference
                    && b.sb_type->pointee)
                    b.sb_type = b.sb_type->pointee;
                b.cls = holder_class;
                b.index = static_cast<std::uint32_t>(own_slots[bind_idx]);
                b.base_cls = src_class;
                b.base_path = holder_path;
                b.type = elem_type;
                bitfield_binding_map_[decl] = b;
            }
            ++bind_idx;
            continue;
        }
        // Same as `__sb` above: each binding is an internal alias for
        // its subobject's storage — an lvalue reference regardless of
        // how the declaration spelled the qualifier.
        TypePtr ref_type =
            module_->types.reference_to(elem_type, RefKind::LValue);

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
            sb_ref = build_field_chain(std::move(sb_ref), src_class,
                                       holder_path, false, n);
            auto fa = make_node(IrKind::FieldAccess, n);
            fa->class_ref = holder_class;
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
            idx->type = module_->types.int_t(::target::IntKind::Int);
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
