#include "ir/coroutine_frame_layout.h"
#include "semantics/lower_coroutines.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <functional>
#include <unordered_map>
#include <unordered_set>

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "parser/rule_helpers.h"
#include "semantics/ast_helpers.h"
#include "semantics/bind_capture_types.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/overload.h"
#include "semantics/resolve_auto.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"

namespace {

// Local AST builders. Each returns an owning NodePtr with kind +
// source locations set from `src` so diagnostics that point at
// synthesised nodes name the original coroutine. None of these
// nodes are tracked by adopt_synth_node — they're real AST nodes
// living inside the FuncDef's body, so their lifetime rides the
// surrounding AST.

NodePtr make_node(NodeKind k, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = make_node(NodeKind::NameRef, src);
    n->text = text;
    return n;
}

NodePtr make_arg_list(const Node& src) {
    return make_node(NodeKind::ArgList, src);
}

// `receiver . member`
NodePtr make_member_access(NodePtr receiver, std::string_view member,
                             const Node& src) {
    auto n = make_node(NodeKind::MemberAccess, src);
    n->punct_id = PunctuatorId::Dot;
    n->children.push_back(std::move(receiver));
    n->children.push_back(make_name_ref(member, src));
    return n;
}

// `receiver -> member`
NodePtr make_arrow_access(NodePtr receiver, std::string_view member,
                            const Node& src) {
    auto n = make_node(NodeKind::MemberAccess, src);
    n->punct_id = PunctuatorId::Arrow;
    n->children.push_back(std::move(receiver));
    n->children.push_back(make_name_ref(member, src));
    return n;
}

// `callee ( args… )`
NodePtr make_call(NodePtr callee, std::vector<NodePtr> args,
                    const Node& src) {
    auto n = make_node(NodeKind::CallExpr, src);
    n->children.push_back(std::move(callee));
    auto al = make_arg_list(src);
    for (auto& a : args) al->children.push_back(std::move(a));
    n->children.push_back(std::move(al));
    return n;
}

NodePtr make_expr_stmt(NodePtr expr, const Node& src) {
    auto n = make_node(NodeKind::ExprStmt, src);
    n->children.push_back(std::move(expr));
    return n;
}

// `Type name [= init];`
NodePtr make_var_decl(NodePtr type, std::string_view name,
                        NodePtr init, const Node& src) {
    auto n = make_node(NodeKind::VarDecl, src);
    n->children.push_back(std::move(type));
    n->children.push_back(make_name_ref(name, src));
    if (init) n->children.push_back(std::move(init));
    return n;
}

NodePtr make_block(const Node& src) {
    return make_node(NodeKind::Block, src);
}

NodePtr make_label_stmt(std::string_view name, NodePtr body, const Node& src) {
    auto n = make_node(NodeKind::LabelStmt, src);
    n->text = name;
    n->children.push_back(make_name_ref(name, src));
    if (body) {
        n->children.push_back(std::move(body));
    } else {
        // An empty Block keeps the LabelStmt's shape uniform —
        // `__coro_final: {}` lowers cleanly (EmptyStmt isn't in the
        // lowerer's stmt dispatch yet).
        n->children.push_back(make_block(src));
    }
    return n;
}

NodePtr make_goto_stmt(std::string_view target, const Node& src) {
    auto n = make_node(NodeKind::GotoStmt, src);
    n->text = target;
    n->children.push_back(make_name_ref(target, src));
    return n;
}

NodePtr make_return_stmt(NodePtr expr, const Node& src) {
    auto n = make_node(NodeKind::ReturnStmt, src);
    if (expr) n->children.push_back(std::move(expr));
    return n;
}

// #2832 — `if (cond) {} else <jump>`: the exit test of a flattened
// `if` / `while` / `for`, and the `await_ready()` test of a suspend
// protocol. Each condition is contextually converted to `bool`
// ([stmt.pre]/4, [conv.general]/4; [expr.await]/5.1) — a class's
// `explicit operator bool`, never its `operator!` — so the jump hangs
// off the `else` of an `if` on the condition itself; `if (!cond)` handed
// a class operand to overload resolution for `!`.
NodePtr unless_cond(NodePtr cond, NodePtr jump, const Node& src) {
    auto if_goto = make_node(NodeKind::IfStmt, src);
    if_goto->children.push_back(std::move(cond));
    if_goto->children.push_back(make_block(src));
    if_goto->children.push_back(std::move(jump));
    return if_goto;
}

// Synthesise `obj.method(args…)` then wrap in ExprStmt — the
// canonical "call a method for its side effects" pattern used
// throughout the prologue / epilogue.
NodePtr make_method_call_stmt(NodePtr obj, std::string_view method,
                                std::vector<NodePtr> args,
                                const Node& src) {
    auto call = make_call(make_member_access(std::move(obj), method, src),
                            std::move(args), src);
    return make_expr_stmt(std::move(call), src);
}

// Register a `Variable` Declaration `name` of type `ast_node`'s slot
// in `func_scope`, set the VarDecl's name-NameRef's `resolved_decl`
// so downstream lookup short-circuits, and return the Declaration.
Declaration* register_local(SymbolTable& st, Scope* func_scope,
                              std::string_view interned_name, Node& var_decl) {
    Declaration* d = st.make_declaration(interned_name, DeclKind::Variable,
                                          func_scope, &var_decl);
    if (var_decl.children.size() >= 2) {
        var_decl.children[1]->resolved_decl = d;
    }
    return d;
}

// Recursively rewrite `co_*` nodes inside `node` (in-place). The
// frame pointer NameRef is taken from `frame_decl`; emitted
// references back-link to it via `resolved_decl`.
//
// Stops at nested function bodies / lambdas so a lambda's own
// `co_*` isn't mis-rewritten by the outer pass.
void rewrite_co_constructs(Node& node, Declaration* frame_decl,
                             std::string_view final_label,
                             SymbolTable& /*st*/);

// Fwd-declared: splices `<type> <name>;` onto a ClassBody. Defined
// further down (between the rewrite helpers and process_funcdef);
// the walker uses it on demand when user `co_await E` spilling
// fires.
bool add_awaiter_field(SymbolTable& st, Node* body, const Node* awaiter_type,
                         std::string_view field_name, const Node& src);

// Forward — same body_has_co predicate the synth pass uses, but
// available in the body of the file's flattening helpers.
bool body_has_co(const Node& body);

// Helper — build `__frame->promise` expression. The frame pointer
// local is referenced via NameRef-with-resolved_decl, then arrow-
// accessed to its `promise` field. Tier 2 routes every promise
// reference through this so the promise lives in the heap-allocated
// frame.
NodePtr promise_ref(Declaration* frame_decl, const Node& src) {
    auto fp = make_name_ref(frame_decl->name, src);
    fp->resolved_decl = frame_decl;
    return make_arrow_access(std::move(fp), "promise", src);
}

NodePtr frame_ref(Declaration* frame_decl, const Node& src) {
    auto fp = make_name_ref(frame_decl->name, src);
    fp->resolved_decl = frame_decl;
    return fp;
}

// Build the suspend-protocol sibling statements for a single
// `co_await E` (at statement context). Tier 2 state-machine
// expansion:
//
//   if (!E.await_ready()) {
//       __frame->state = K;
//       E.await_suspend();          // (no handle-arg yet — Tier 3)
//       return;                     // exit resume function
//   }
// __coro_resume_K: {}
//   E.await_resume();
//
// The walker that fires this splices the returned vector into the
// parent block at the original statement's position. The label is
// a sibling of the if-stmt (not nested inside), so the resume
// function's top-level dispatcher (`if (state == K) goto
// __coro_resume_K;`) can target it via cpplet's Goto-walk-up
// semantics.
//
// Awaiter `E` is evaluated up to 3 times — once for `await_ready`,
// once for `await_suspend`, once for `await_resume`. For the
// stateless awaiters cpplet currently exercises (`suspend_never`,
// `suspend_always`, `yield_value` returning a fresh prvalue)
// this is observationally correct. Spilling the awaiter to a
// frame field for single-evaluation semantics is a Tier 3+ task.
// Tier 3 — spilled-awaiter protocol. Stores `E` into a heap frame
// field (`__frame->field_name = E`) before any await_ready /
// await_suspend / await_resume call, so the awaiter is evaluated
// exactly once and its state survives across the suspend's return.
// Needed for stateful awaiters; for stateless ones the
// observational behaviour matches `build_suspend_protocol`.
//
// The field must already exist on the frame class with a matching
// type; `lower_coroutines` extends the frame class with
// `__awaiter_init` / `__awaiter_final` / `__awaiter_yield` fields
// whose types are looked up from the promise's `initial_suspend` /
// `final_suspend` / `yield_value` method return types.
// Literal for a state value; negatives get the UnaryOp-Minus shape
// the rest of the pass uses (the parser never produces negative
// IntegerLits, and downstream folding expects that invariant).
NodePtr make_state_value(int v, const Node& src) {
    auto lit = make_node(NodeKind::IntegerLit, src);
    lit->int_value = v >= 0 ? v : -v;
    if (v >= 0) return lit;
    auto neg = make_node(NodeKind::UnaryOp, src);
    neg->punct_id = PunctuatorId::Minus;
    neg->children.push_back(std::move(lit));
    return neg;
}

// Sentinel for `stored_state`: "write the dispatcher slot number".
constexpr int kStoreSlotNumber = INT_MIN;

// [expr.await]/5.1 — what the result of `e.await_suspend(h)` asks of the
// suspended coroutine: `void` stays suspended; `bool` stays suspended iff
// the call returned true (false resumes it at once); a
// `coroutine_handle` stays suspended and resumes the handle it returned
// (symmetric transfer). Decided from the awaiter class's declared
// `await_suspend` by `await_suspend_result`; `Void` is the default for
// an awaiter whose class cannot be read.
enum class SuspendResult { Void, Bool, Handle };

// The declared `await_suspend` of an awaiter, as the protocol needs it:
// its result kind, and — when its parameter is a `coroutine_handle<P>`
// for a promise type `P` — that handle class, whose `from_address`
// builds the argument `h` from the frame pointer (the frame pointer
// itself converts only to `coroutine_handle<>`, std/coroutine's
// `coroutine_handle(void*)`).
struct AwaitSuspend {
    SuspendResult result = SuspendResult::Void;
    const Node* handle_class = nullptr;
};

// The handle `h` passed to `await_suspend`: the frame pointer, or
// `<handle class>::from_address(__frame)`.
NodePtr await_suspend_handle_arg(Declaration* frame_decl,
                                 const AwaitSuspend& shape, const Node& src) {
    if (!shape.handle_class) return frame_ref(frame_decl, src);
    auto qn = make_node(NodeKind::QualifiedName, src);
    qn->children.push_back(deep_copy(*shape.handle_class));
    qn->children.push_back(make_name_ref("from_address", src));
    std::vector<NodePtr> args;
    args.push_back(frame_ref(frame_decl, src));
    return make_call(std::move(qn), std::move(args), src);
}

// `if (!aw.await_ready()) { … <suspend> … }` — the suspend half of the
// protocol, after `__frame->state = K;` has been stored: call
// `await_suspend(h)` and leave the resume function as its result asks.
void append_await_suspend(NodePtr call, SuspendResult kind, Node& if_body,
                          const Node& src) {
    switch (kind) {
        case SuspendResult::Void:
            if_body.children.push_back(make_expr_stmt(std::move(call), src));
            if_body.children.push_back(make_return_stmt(nullptr, src));
            return;
        case SuspendResult::Bool: {
            // `if (aw.await_suspend(h)) return;` — false falls through to
            // the resume label: the coroutine resumes without suspending.
            auto if_stmt = make_node(NodeKind::IfStmt, src);
            if_stmt->children.push_back(std::move(call));
            if_stmt->children.push_back(make_return_stmt(nullptr, src));
            if_body.children.push_back(std::move(if_stmt));
            return;
        }
        case SuspendResult::Handle:
        {
            // `__cpplet_coro_transfer(aw.await_suspend(h).address());
            // return;` — whoever resumed this coroutine resumes the
            // returned one next, so a chain of transfers takes no stack
            // ([expr.await]/5.1.1, its note).
            std::vector<NodePtr> to;
            to.push_back(make_call(make_member_access(std::move(call), "address", src), {}, src));
            if_body.children.push_back(make_expr_stmt(
                make_call(make_name_ref("__cpplet_coro_transfer", src), std::move(to), src), src));
            if_body.children.push_back(make_return_stmt(nullptr, src));
            return;
        }
    }
}

// Defined with the awaiter-lifetime state below.
NodePtr track_awaiter(SymbolTable& st, Declaration* frame_decl, std::string_view field,
                      const Node& src);
// Defined with the liveness flags of the spilled locals.
NodePtr end_if_alive(SymbolTable& st, Declaration* frame_decl, std::string_view member,
                     const Node& src);

// `stored_state` is what the suspension writes into `__frame->state`;
// by default it is `state_K` (the dispatcher slot / label number).
// The FINAL suspend point passes -1 instead: `done()` is defined as
// "suspended at the final suspend point" and the interp spells that
// `state == -1` — storing the slot number there clobbered the -1 set
// at `__coro_final:` and `done()` never became true (#273). The
// `__coro_resume_<K>` label keeps the slot number either way (a done
// coroutine is never dispatched back in — see the -1 guard in
// `build_resume_body`).
std::vector<NodePtr> build_spilled_protocol(
        SymbolTable& st, NodePtr e, Declaration* frame_decl,
        int state_K, std::string_view field_name, const Node& src,
        int stored_state = kStoreSlotNumber,
        const AwaitSuspend& suspend = AwaitSuspend{}) {
    if (stored_state == kStoreSlotNumber) stored_state = state_K;
    std::vector<NodePtr> out;
    if (!e) return out;

    // __frame->field = E;
    {
        auto spill = make_node(NodeKind::BinaryOp, src);
        spill->punct_id = PunctuatorId::Assign;
        // #2070 — the awaiter field is INITIALISED from `E` (ast.h).
        spill->is_init_assign = true;
        spill->children.push_back(
            make_arrow_access(frame_ref(frame_decl, src), field_name, src));
        spill->children.push_back(std::move(e));
        out.push_back(make_expr_stmt(std::move(spill), src));
    }
    if (NodePtr raise = track_awaiter(st, frame_decl, field_name, src))
        out.push_back(std::move(raise));

    auto access = [&]() {
        return make_arrow_access(frame_ref(frame_decl, src), field_name, src);
    };

    // __frame->field.await_ready(), the `else` suspends
    auto ready_call = make_call(
        make_member_access(access(), "await_ready", src),
        {}, src);

    // { __frame->state = K; __frame->field.await_suspend(__frame); return; }
    auto if_body = make_block(src);
    {
        auto assign = make_node(NodeKind::BinaryOp, src);
        assign->punct_id = PunctuatorId::Assign;
        assign->children.push_back(
            make_arrow_access(frame_ref(frame_decl, src), "state", src));
        assign->children.push_back(make_state_value(stored_state, src));
        if_body->children.push_back(make_expr_stmt(std::move(assign), src));
    }
    {
        std::vector<NodePtr> sargs;
        sargs.push_back(await_suspend_handle_arg(frame_decl, suspend, src));
        auto call = make_call(
            make_member_access(access(), "await_suspend", src),
            std::move(sargs), src);
        append_await_suspend(std::move(call), suspend.result, *if_body, src);
    }

    out.push_back(unless_cond(std::move(ready_call), std::move(if_body), src));

    // __coro_resume_K: {}
    std::string lbl_raw = "__coro_resume_" + std::to_string(state_K);
    std::string_view lbl = st.intern(lbl_raw);
    out.push_back(make_label_stmt(lbl, nullptr, src));

    // __frame->field.await_resume();
    out.push_back(make_method_call_stmt(
        access(), "await_resume", {}, src));

    return out;
}

// Build the protocol for an arbitrary awaiter expression `e`.
// Emits the 3-statement sequence at the parent block's level so
// the resume function's top dispatcher can target the label.
std::vector<NodePtr> build_suspend_protocol(
        SymbolTable& st, NodePtr e, Declaration* frame_decl,
        int state_K, const Node& src,
        int stored_state = kStoreSlotNumber,
        const AwaitSuspend& suspend = AwaitSuspend{}) {
    if (stored_state == kStoreSlotNumber) stored_state = state_K;
    std::vector<NodePtr> out;
    if (!e) return out;

    // E.await_ready(), the `else` suspends
    auto ready_call = make_call(
        make_member_access(deep_copy(*e), "await_ready", src),
        {}, src);

    // { __frame->state = K; E.await_suspend(); return; }
    auto if_body = make_block(src);
    {
        auto assign = make_node(NodeKind::BinaryOp, src);
        assign->punct_id = PunctuatorId::Assign;
        assign->children.push_back(
            make_arrow_access(frame_ref(frame_decl, src), "state", src));
        assign->children.push_back(make_state_value(stored_state, src));
        if_body->children.push_back(make_expr_stmt(std::move(assign), src));
    }
    // E.await_suspend(__frame) — passing the void*-equivalent frame
    // pointer. Standard C++ wants `coroutine_handle<>::from_address(p)`
    // here; cpplet's std/coroutine awaiters accept a `void*` overload
    // alongside the standard `coroutine_handle<>` one. Synthesising
    // a real `coroutine_handle<>::from_address` call would need
    // TemplateId-static-method dispatch from a synth call site —
    // Tier 3+ work.
    {
        std::vector<NodePtr> sargs;
        sargs.push_back(await_suspend_handle_arg(frame_decl, suspend, src));
        auto call = make_call(
            make_member_access(deep_copy(*e), "await_suspend", src),
            std::move(sargs), src);
        append_await_suspend(std::move(call), suspend.result, *if_body, src);
    }

    out.push_back(unless_cond(std::move(ready_call), std::move(if_body), src));

    // __coro_resume_K: {}
    std::string lbl_raw = "__coro_resume_" + std::to_string(state_K);
    std::string_view lbl = st.intern(lbl_raw);
    out.push_back(make_label_stmt(lbl, nullptr, src));

    // E.await_resume();
    out.push_back(make_method_call_stmt(std::move(e), "await_resume", {}, src));
    return out;
}

// [class.copy.elision]/3, [expr.prim.id.unqual]/4 — the operand of
// `co_return x;` that names an IMPLICITLY MOVABLE entity of the
// coroutine (a non-volatile automatic object, or an rvalue reference to
// one, declared in its body or its parameter list) is an xvalue, so
// `promise.return_value(x)` picks `return_value(T&&)`. The rewrite below
// routes every such name through the frame (`__frame->field`), which
// would read as an lvalue, so the operand is spelled
// `static_cast<T&&>(x)` here, while the name still resolves to its
// declaration (#2505).
bool declared_in_function(const Declaration& d, const Scope* func_scope) {
    for (const Scope* s = d.owning_scope; s; s = s->parent)
        if (s == func_scope) return true;
    return false;
}

// Does the SPELLED type node name an object type whose identity the
// spelling settles — a builtin, or a class (template) named directly,
// cv-qualified or not? An alias (`using LR = C&;`), a template parameter,
// `decltype`, a placeholder, an array or a function type may hide a
// reference or need decay, so the co_return implicit move declines on
// them (#2505 review F1): not moving is the safe direction.
bool spelled_type_is_certain(const Node& t) {
    const Node* n = &t;
    while (n && n->kind == NodeKind::QualifiedType)
        n = n->children.empty() ? nullptr : n->children[0].get();
    if (!n) return false;
    if (n->kind == NodeKind::BuiltinType)
        return n->text != "auto" && n->text != "decltype";
    const Node* leaf = n;
    if (leaf->kind == NodeKind::QualifiedName && !leaf->children.empty())
        leaf = leaf->children.back().get();
    if (leaf && leaf->kind == NodeKind::TemplateId && !leaf->children.empty())
        leaf = leaf->children[0].get();
    // `ns::Tmpl<int>` is `TemplateId(QualifiedName(ns, Tmpl), …)`; the
    // resolver pins the QualifiedName itself, not its leaf.
    const Declaration* qualified = nullptr;
    if (leaf && leaf->kind == NodeKind::QualifiedName && !leaf->children.empty()) {
        qualified = leaf->resolved_decl;
        leaf = leaf->children.back().get();
    }
    if (!leaf || leaf->kind != NodeKind::NameRef) return false;
    const Declaration* d = leaf->resolved_decl ? leaf->resolved_decl : qualified;
    if (!d) return false;
    if (d->kind != DeclKind::Type || !d->ast_node) return false;
    const Node* a = d->ast_node;
    if (a->kind == NodeKind::TemplateDecl && !a->children.empty() && a->children.back())
        a = a->children.back().get();
    return a->kind == NodeKind::ClassDecl;
}

void move_implicitly_movable_co_return_operands(SymbolTable& st, Node& node,
                                                  const Scope* func_scope) {
    switch (node.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
        case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    for (auto& c : node.children)
        if (c) move_implicitly_movable_co_return_operands(st, *c, func_scope);
    if (node.kind != NodeKind::CoReturnStmt || node.children.empty()
        || !node.children[0])
        return;
    NodePtr* slot = &node.children[0];
    while ((*slot)->kind == NodeKind::ParenExpr && (*slot)->children.size() == 1
           && (*slot)->children[0])
        slot = &(*slot)->children[0];
    const Node& name = **slot;
    if (name.kind != NodeKind::NameRef || !name.resolved_decl) return;
    const Declaration& d = *name.resolved_decl;
    if (d.kind != DeclKind::Variable || d.is_static_local || !d.ast_node
        || (d.ast_node->kind != NodeKind::VarDecl
            && d.ast_node->kind != NodeKind::ParamDecl)
        || d.ast_node->is_pack || d.ast_node->children.empty()
        || !d.ast_node->children[0] || !declared_in_function(d, func_scope))
        return;
    const Node& type = *d.ast_node->children[0];
    NodePtr cast_type;
    if (type.kind == NodeKind::ReferenceType) {
        // An rvalue reference is implicitly movable; an lvalue one is not.
        if (type.punct_id != PunctuatorId::LogicalAnd || type.children.empty()
            || !type.children[0] || !spelled_type_is_certain(*type.children[0]))
            return;
        // A LOCAL `T&& x = init;` is truly an rvalue reference only when
        // its initializer is an rvalue: `auto&& x = lvalue` deduces an
        // LVALUE reference, but the resolved tree keeps the spelled `&&`
        // (#2505 review F1). Only the provably-xvalue initializer — a
        // `static_cast<U&&>(…)` — is trusted; anything else declines
        // (not moving is the safe direction).
        if (d.ast_node->kind == NodeKind::VarDecl) {
            const Node* init = d.ast_node->children.size() >= 3
                                   ? d.ast_node->children[2].get() : nullptr;
            while (init && init->kind == NodeKind::ParenExpr
                   && init->children.size() == 1)
                init = init->children[0].get();
            if (!init || init->kind != NodeKind::NamedCast
                || init->keyword_id != KeywordId::StaticCast
                || init->children.empty() || !init->children[0]
                || init->children[0]->kind != NodeKind::ReferenceType
                || init->children[0]->punct_id != PunctuatorId::LogicalAnd)
                return;
        }
        cast_type = deep_copy(type);
    } else {
        if (!spelled_type_is_certain(type)) return;
        for (const Node* q = &type; q && q->kind == NodeKind::QualifiedType;
             q = q->children.empty() ? nullptr : q->children[0].get())
            if (q->keyword_id == KeywordId::Volatile) return;
        cast_type = make_node(NodeKind::ReferenceType, name);
        cast_type->punct_id = PunctuatorId::LogicalAnd;
        cast_type->children.push_back(deep_copy(type));
    }
    auto cast = make_node(NodeKind::NamedCast, name);
    cast->text = st.intern("static_cast");
    cast->keyword_id = KeywordId::StaticCast;
    cast->children.push_back(std::move(cast_type));
    cast->children.push_back(std::move(*slot));
    *slot = std::move(cast);
}

// #2095 review F3 — where a coroutine local's lifetime ENDS. A spilled
// local lives in its frame member, and flattening splices the blocks and
// loop bodies it was declared in into one statement list, so the scope
// exits that destroyed it are gone by the time `spill_locals` runs. This
// pass, run on the user body BEFORE flattening, writes each exit down as
// an `ExprStmt` marked `ends_spilled_local` naming the local (ast.h): at
// the end of its block (after the loop, for a `for` init declaration),
// and — collected per jump in `lifetime_end_at_jump`, emitted by the
// rewrites that turn the jump into a `goto` — before a `break` /
// `continue` that leaves the block and before the `goto __coro_final` of
// a `co_return`. The IR lowering destroys the object in the member once
// the name is `__frame->member`, and lowers the statement to nothing for
// a local that was not spilled (its own scope destroys it). A user
// `goto` gets the ends of the scopes it leaves and of the declarations
// it jumps back past ([stmt.jump]/2, #2613); an exception and
// `coroutine_handle::destroy()` at a suspend point are covered by the
// liveness flags of `add_liveness_flags` instead, because which locals
// are alive there is not a static fact of the flattened body.
struct LifetimeFrame {
    enum Kind { Block, Loop, Switch } kind = Block;
    // The statement whose scope this is (a Block, a loop, a `switch`, an
    // `if` with a header declaration): a `goto` leaves the frame unless
    // its label lies inside `owner`.
    const Node* owner = nullptr;
    std::vector<std::pair<const Node*, Declaration*>> decls;
};
std::unordered_map<const Node*, std::vector<NodePtr>> lifetime_end_at_jump;

// A `co_return` inside a handler leaves the handler BEFORE the scopes
// around its `try` statement: the handler's locals and its parameter are
// destroyed, then the exception object ([except.throw]/4: when the
// handler exits), and only then the locals outside the `try`. The ends a
// `co_return` records in `lifetime_end_at_jump` stop at its innermost
// handler; for each handler it leaves, one exit names the `try` statement
// and the ends between that statement and the next handler out (or the
// function body). `rewrite_co_return` turns them into a hop through a
// label right after each `try` (`insert_handler_exits`).
struct HandlerExit {
    const Node* try_stmt;
    std::vector<NodePtr> ends_after;
};
std::unordered_map<const Node*, std::vector<HandlerExit>> co_return_handler_exits;
// The statements to insert right after each `try` statement.
std::unordered_map<const Node*, std::vector<NodePtr>> after_try;
int handler_exit_counter = 0;

// #2613 — the user labels of the body and each node's parent, for the
// scopes a `goto` leaves (`mark_goto_lifetime_ends`). Filled before
// `mark_local_lifetime_ends` runs.
struct GotoTargets {
    std::unordered_map<std::string_view, const Node*> label;
    std::unordered_map<const Node*, const Node*> parent;
};
GotoTargets goto_targets;

void collect_goto_targets(const Node& n) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    if (n.kind == NodeKind::LabelStmt && !n.children.empty() && n.children[0])
        goto_targets.label[n.children[0]->text] = &n;
    for (const NodePtr& c : n.children) {
        if (!c) continue;
        goto_targets.parent[c.get()] = &n;
        collect_goto_targets(*c);
    }
}

Declaration* find_decl_for_vardecl(Scope* root, Node* vd);

NodePtr make_lifetime_end(const Node& vd, Declaration* d) {
    auto stmt = make_node(NodeKind::ExprStmt, vd);
    stmt->ends_spilled_local = true;
    auto nr = make_name_ref(d->name, vd);
    nr->resolved_decl = d;
    stmt->children.push_back(std::move(nr));
    return stmt;
}

void append_frame_ends(const LifetimeFrame& f, std::vector<NodePtr>& out) {
    for (auto it = f.decls.rbegin(); it != f.decls.rend(); ++it)
        out.push_back(make_lifetime_end(*it->first, it->second));
}

void record_local_decl(Node& stmt, Scope* func_scope, LifetimeFrame& f) {
    // `constexpr T x …;` too (`frame_local_decl`).
    Node& c = stmt.kind == NodeKind::DeclModifierList && !stmt.children.empty()
                      && stmt.children.back()
                  ? *stmt.children.back() : stmt;
    if (c.kind != NodeKind::VarDecl || c.children.size() < 2
        || !c.children[1] || c.children[1]->kind != NodeKind::NameRef
        || !c.children[0] || c.children[0]->kind == NodeKind::ReferenceType)
        return;
    if (Declaration* d = find_decl_for_vardecl(func_scope, &c))
        if (!d->is_static_local) f.decls.push_back({&c, d});
}

void mark_local_lifetime_ends(Node& n, std::vector<LifetimeFrame>& stack,
                              Scope* func_scope);

// #2798 — the declaration an `if` / `switch` / `while` HEADER carries:
// the init-statement of `if (T k = e; c)` / `switch (T k = e; c)` or
// the condition declaration of `if (T k = e)` / `switch (T k = e)` /
// `while (T k = e)`. The parser parks either in slot 0 (lower_stmt.cpp
// `lower_if`); a multi-declarator init arrives wrapped in a `Block`.
const Node* header_decl(const Node& s) {
    if (s.kind != NodeKind::IfStmt && s.kind != NodeKind::SwitchStmt
        && s.kind != NodeKind::WhileStmt)
        return nullptr;
    if (s.children.empty() || !rules::is_header_stmt(s.children[0].get()))
        return nullptr;
    return s.children[0].get();
}

void record_header_decls(const Node& s, Scope* func_scope, LifetimeFrame& f) {
    const Node* h = header_decl(s);
    if (!h) return;
    if (h->kind == NodeKind::Block) {
        for (const NodePtr& c : h->children)
            if (c) record_local_decl(*c, func_scope, f);
        return;
    }
    record_local_decl(*const_cast<Node*>(h), func_scope, f);
}

// A `for` (init declaration) or an `if` / `switch` (header declaration)
// that is NOT directly in a block (an `if` / `else` branch, an unbraced
// loop body, a `case` label's statement): its declaration still dies
// when the statement ends, and there is no block to put that end in
// after it, so the statement becomes `{ for (...) ...; <ends> }`, which
// is what a substatement's own scope is ([stmt.pre]/8) (#2095 review r2,
// #2798). A `while` condition declaration dies per iteration instead
// (see the loop arm below), so it is not wrapped.
void wrap_header_decl_ends(NodePtr& slot, Scope* func_scope) {
    if (!slot || slot->children.empty() || !slot->children[0]) return;
    LifetimeFrame init;
    if (slot->kind == NodeKind::ForStmt)
        record_local_decl(*slot->children[0], func_scope, init);
    else if (slot->kind == NodeKind::IfStmt || slot->kind == NodeKind::SwitchStmt)
        record_header_decls(*slot, func_scope, init);
    if (init.decls.empty()) return;
    auto block = make_block(*slot);
    block->children.push_back(std::move(slot));
    std::vector<NodePtr> ends;
    append_frame_ends(init, ends);
    for (auto& e : ends) block->children.push_back(std::move(e));
    slot = std::move(block);
}

// #2613 — [stmt.jump]/2: a `goto` destroys the locals of every scope it
// transfers out of and those it jumps BACK past (declared after the
// label in the scope both share). The frames on `stack` whose owner does
// not enclose the label are left whole; in the innermost one that does,
// the declarations recorded so far that sit at or after the label's
// statement are jumped back past (a forward jump past a declaration
// into its scope is ill-formed, so none of those is recorded yet). The
// ends go to `lifetime_end_at_jump`, emitted by `end_lifetimes_at_gotos`.
void mark_goto_lifetime_ends(const Node& g, const std::vector<LifetimeFrame>& stack) {
    if (g.children.empty() || !g.children[0]) return;
    auto lit = goto_targets.label.find(g.children[0]->text);
    if (lit == goto_targets.label.end()) return;
    auto parent_of = [](const Node* x) -> const Node* {
        auto it = goto_targets.parent.find(x);
        return it == goto_targets.parent.end() ? nullptr : it->second;
    };
    std::vector<NodePtr> ends;
    for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
        // The child of the frame's owner that holds the label, if any.
        const Node* in_owner = it->owner ? lit->second : nullptr;
        while (in_owner && parent_of(in_owner) != it->owner)
            in_owner = parent_of(in_owner);
        if (!in_owner) {
            append_frame_ends(*it, ends);
            continue;
        }
        const auto& kids = it->owner->children;
        auto index_of = [&](const Node* c) -> std::ptrdiff_t {
            for (std::size_t k = 0; k < kids.size(); ++k)
                if (kids[k].get() == c) return static_cast<std::ptrdiff_t>(k);
            return -1;
        };
        const std::ptrdiff_t at_label = index_of(in_owner);
        for (auto d = it->decls.rbegin(); d != it->decls.rend(); ++d) {
            const std::ptrdiff_t at_decl = index_of(d->first);
            if (at_label >= 0 && at_decl >= at_label)
                ends.push_back(make_lifetime_end(*d->first, d->second));
        }
        break;
    }
    if (!ends.empty()) lifetime_end_at_jump[&g] = std::move(ends);
}

NodePtr goto_ending_lifetimes(const Node& j, std::string_view label);

// Each user `goto` that `mark_goto_lifetime_ends` gave lifetime ends
// becomes `{ <ends…>; goto L; }` in its slot.
void end_lifetimes_at_gotos(Node& n) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    for (NodePtr& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::GotoStmt && lifetime_end_at_jump.count(c.get())
            && !c->children.empty() && c->children[0]) {
            c = goto_ending_lifetimes(*c, c->children[0]->text);
            continue;
        }
        end_lifetimes_at_gotos(*c);
    }
}

void mark_local_lifetime_ends(Node& n, std::vector<LifetimeFrame>& stack,
                              Scope* func_scope) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    if (n.kind == NodeKind::Block) {
        stack.push_back({});
        stack.back().owner = &n;
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            if (!n.children[i]) continue;
            Node& c = *n.children[i];
            mark_local_lifetime_ends(c, stack, func_scope);
            record_local_decl(c, func_scope, stack.back());
            // A `for` init declaration lives until the loop ends, an
            // `if` / `switch` header declaration until the statement
            // ends (#2798).
            LifetimeFrame init;
            if (c.kind == NodeKind::ForStmt && !c.children.empty() && c.children[0])
                record_local_decl(*c.children[0], func_scope, init);
            else if (c.kind == NodeKind::IfStmt || c.kind == NodeKind::SwitchStmt)
                record_header_decls(c, func_scope, init);
            std::vector<NodePtr> ends;
            append_frame_ends(init, ends);
            for (auto& e : ends)
                n.children.insert(n.children.begin() + static_cast<std::ptrdiff_t>(++i),
                                  std::move(e));
        }
        std::vector<NodePtr> ends;
        append_frame_ends(stack.back(), ends);
        stack.pop_back();
        for (auto& e : ends) n.children.push_back(std::move(e));
        return;
    }
    // A header Block (a multi-declarator init-statement, or a split
    // structured binding, #2624) is no scope of its own: its declarations
    // are the statement's (`record_header_decls`), so it is walked without
    // a frame — a frame put their ends at the header's own end, killing
    // them before the condition, and kept the header from being lifted.
    auto visit = [&](Node& c) {
        if (c.kind == NodeKind::Block && header_decl(n) == &c) {
            for (NodePtr& g : c.children)
                if (g) mark_local_lifetime_ends(*g, stack, func_scope);
            return;
        }
        mark_local_lifetime_ends(c, stack, func_scope);
    };
    const bool loop = n.kind == NodeKind::WhileStmt || n.kind == NodeKind::DoStmt
                      || n.kind == NodeKind::ForStmt;
    if (loop || n.kind == NodeKind::SwitchStmt) {
        LifetimeFrame f;
        f.kind = loop ? LifetimeFrame::Loop : LifetimeFrame::Switch;
        f.owner = &n;
        stack.push_back(std::move(f));
        // #2798 — `while (T k = e) body` declares `k` afresh on every
        // iteration ([stmt.while]/2): it dies at the end of the body, at
        // a `break` / `continue` out of it (both leave the iteration),
        // and when the condition fails — the last one is not a statement
        // of the body, so its ends are parked on the WhileStmt itself
        // for `flatten_while_with_co`'s exit `goto`.
        const bool per_iteration_decl = n.kind == NodeKind::WhileStmt
                                        && header_decl(n);
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            if (!n.children[i]) continue;
            if (per_iteration_decl && i == 1) {
                LifetimeFrame iter;
                iter.owner = &n;
                record_header_decls(n, func_scope, iter);
                stack.push_back(std::move(iter));
                mark_local_lifetime_ends(*n.children[i], stack, func_scope);
                wrap_header_decl_ends(n.children[i], func_scope);
                LifetimeFrame done = std::move(stack.back());
                stack.pop_back();
                if (done.decls.empty()) continue;
                NodePtr& body = n.children[i];
                if (body->kind != NodeKind::Block) {
                    auto block = make_block(*body);
                    block->children.push_back(std::move(body));
                    body = std::move(block);
                }
                std::vector<NodePtr> ends;
                append_frame_ends(done, ends);
                for (auto& e : ends) body->children.push_back(std::move(e));
                std::vector<NodePtr> exit_ends;
                append_frame_ends(done, exit_ends);
                lifetime_end_at_jump[&n] = std::move(exit_ends);
                continue;
            }
            visit(*n.children[i]);
            // The `for` init declaration belongs to the loop's frame: a
            // `co_return` in the body destroys it, a `break` does not.
            // So does a `switch` header declaration: a `break` leaves
            // for the statement's end, which destroys it (#2798).
            if (n.kind == NodeKind::ForStmt && i == 0)
                record_local_decl(*n.children[i], func_scope, stack.back());
            else if (n.kind == NodeKind::SwitchStmt && i == 0)
                record_header_decls(n, func_scope, stack.back());
            else
                wrap_header_decl_ends(n.children[i], func_scope);
        }
        stack.pop_back();
        return;
    }
    // #2798 — an `if` header declaration is in scope in both branches:
    // a jump out of either leaves its scope.
    const bool if_decl = n.kind == NodeKind::IfStmt && header_decl(n);
    if (if_decl) {
        LifetimeFrame hdr;
        hdr.owner = &n;
        record_header_decls(n, func_scope, hdr);
        stack.push_back(std::move(hdr));
    }
    for (auto& c : n.children) {
        if (!c) continue;
        visit(*c);
        wrap_header_decl_ends(c, func_scope);
    }
    if (if_decl) stack.pop_back();
    if (n.kind == NodeKind::GotoStmt) {
        mark_goto_lifetime_ends(n, stack);
        return;
    }
    const bool is_break = n.kind == NodeKind::BreakStmt;
    const bool is_continue = n.kind == NodeKind::ContinueStmt;
    if (n.kind != NodeKind::CoReturnStmt && !is_break && !is_continue) return;
    auto parent_of = [](const Node* x) -> const Node* {
        auto it = goto_targets.parent.find(x);
        return it == goto_targets.parent.end() ? nullptr : it->second;
    };
    std::vector<NodePtr> ends;
    std::vector<HandlerExit> exits;
    for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
        if (is_break && it->kind != LifetimeFrame::Block) break;
        if (is_continue && it->kind == LifetimeFrame::Loop) break;
        append_frame_ends(*it, ends);
        if (n.kind != NodeKind::CoReturnStmt) continue;
        // A handler's compound statement: the `co_return` leaves the
        // handler here, before any scope outside its `try`.
        const Node* clause = parent_of(it->owner);
        const Node* try_stmt = clause && clause->kind == NodeKind::CatchClause
                                   ? parent_of(clause) : nullptr;
        if (!try_stmt || try_stmt->kind != NodeKind::TryStmt) continue;
        if (exits.empty()) {
            if (!ends.empty()) lifetime_end_at_jump[&n] = std::move(ends);
        } else {
            exits.back().ends_after = std::move(ends);
        }
        ends.clear();
        exits.push_back({try_stmt, {}});
    }
    if (exits.empty()) {
        if (!ends.empty()) lifetime_end_at_jump[&n] = std::move(ends);
        return;
    }
    exits.back().ends_after = std::move(ends);
    co_return_handler_exits[&n] = std::move(exits);
}

// The lifetime ends recorded for the jump `j`, ahead of the `goto` that
// replaces it: `{ <ends…>; goto L; }`, or the bare `goto` when none.
NodePtr goto_ending_lifetimes(const Node& j, std::string_view label) {
    NodePtr g = make_goto_stmt(label, j);
    auto it = lifetime_end_at_jump.find(&j);
    if (it == lifetime_end_at_jump.end()) return g;
    auto block = make_block(j);
    for (auto& e : it->second) block->children.push_back(std::move(e));
    lifetime_end_at_jump.erase(it);
    block->children.push_back(std::move(g));
    return block;
}

// Defined with the promise's state below.
bool co_return_operand_is_void(SymbolTable& st, const Node& e);

// Replace `co_return [E];` (CoReturnStmt) with a Block:
//   { __frame->promise.return_void(); goto __coro_final; }
// or with the operand-bearing variant.
NodePtr rewrite_co_return(SymbolTable& st, Node& cr, Declaration* frame_decl,
                            std::string_view final_label) {
    auto block = make_block(cr);
    if (cr.children.empty()) {
        // `co_return;`
        block->children.push_back(make_method_call_stmt(
            promise_ref(frame_decl, cr), "return_void", {}, cr));
    } else if (co_return_operand_is_void(st, *cr.children[0])) {
        // [stmt.return.coroutine]/2.2: `co_return E;` with `E` of type
        // `void` evaluates `E`, then calls `return_void()`.
        block->children.push_back(make_expr_stmt(std::move(cr.children[0]), cr));
        block->children.push_back(make_method_call_stmt(
            promise_ref(frame_decl, cr), "return_void", {}, cr));
    } else {
        // `co_return E;`; a comma expression is the one argument, not two.
        std::vector<NodePtr> args;
        if (cr.children[0]->kind == NodeKind::CommaExpr) {
            auto paren = make_node(NodeKind::ParenExpr, cr);
            paren->children.push_back(std::move(cr.children[0]));
            cr.children[0] = std::move(paren);
        }
        args.push_back(std::move(cr.children[0]));
        block->children.push_back(make_expr_stmt(make_call(
            make_member_access(promise_ref(frame_decl, cr),
                                "return_value", cr),
            std::move(args), cr), cr));
    }
    auto exits = co_return_handler_exits.find(&cr);
    if (exits == co_return_handler_exits.end()) {
        block->children.push_back(goto_ending_lifetimes(cr, final_label));
        return block;
    }
    // Out of each handler through the label after its `try`:
    //   <handler's ends>; goto __hexit_K;        (in the handler)
    //   try … catch …; goto __hskip_K; __hexit_K: <ends>; goto <next>;
    //   __hskip_K: {}                            (after the `try`)
    std::vector<std::string_view> exit_labels, skip_labels;
    for (std::size_t i = 0; i < exits->second.size(); ++i) {
        const std::string k = std::to_string(++handler_exit_counter);
        exit_labels.push_back(st.intern("__hexit_" + k));
        skip_labels.push_back(st.intern("__hskip_" + k));
    }
    block->children.push_back(goto_ending_lifetimes(cr, exit_labels[0]));
    for (std::size_t i = 0; i < exits->second.size(); ++i) {
        HandlerExit& h = exits->second[i];
        std::vector<NodePtr>& out = after_try[h.try_stmt];
        const std::string_view skip = skip_labels[i];
        out.push_back(make_goto_stmt(skip, cr));
        out.push_back(make_label_stmt(exit_labels[i], nullptr, cr));
        for (NodePtr& e : h.ends_after) out.push_back(std::move(e));
        out.push_back(make_goto_stmt(i + 1 < exits->second.size() ? exit_labels[i + 1]
                                                                  : final_label,
                                     cr));
        out.push_back(make_label_stmt(skip, nullptr, cr));
    }
    co_return_handler_exits.erase(exits);
    return block;
}

// Put the handler exits `rewrite_co_return` built after their `try`
// statements: in the statement list that holds one, or — a `try` in a
// substatement slot — in a block made around it, which the exit's
// `goto` reaches as an enclosing block.
void insert_handler_exits(Node& n) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (!n.children[i]) continue;
        insert_handler_exits(*n.children[i]);
        auto it = after_try.find(n.children[i].get());
        if (it == after_try.end()) continue;
        std::vector<NodePtr> stmts = std::move(it->second);
        after_try.erase(it);
        if (n.kind != NodeKind::Block) {
            auto wrap = make_block(*n.children[i]);
            wrap->children.push_back(std::move(n.children[i]));
            for (NodePtr& st : stmts) wrap->children.push_back(std::move(st));
            n.children[i] = std::move(wrap);
            continue;
        }
        for (std::size_t j = 0; j < stmts.size(); ++j)
            n.children.insert(n.children.begin() + static_cast<std::ptrdiff_t>(i + 1 + j),
                              std::move(stmts[j]));
        i += stmts.size();
    }
}

// Co-await counter local to a function. Different function bodies
// independently number their `__co_a_*` temps.
int co_await_counter = 0;

// Tier 3 — awaiter spilling. When non-empty, the rewrite walker
// emits a spilled-protocol for `co_yield` (single evaluation of
// `promise.yield_value(V)` stored in `__frame->__awaiter_yield`).
// Set by `process_funcdef` after looking up the promise's
// `yield_value` return type; cleared to "" if the type can't be
// resolved (the walker then falls back to 3-eval).
std::string_view yield_spill_field;

// For user-level `co_await E` spilling: the frame's ClassBody (so
// the walker can splice a `__awaiter_K` field on demand) plus the
// user-body scope (for `infer_type` lookups on E's NameRefs). Set
// by `process_funcdef`; cleared after the walk so non-coroutine
// FuncDefs walked next don't accidentally inherit them.
Node* coro_frame_body_for_spill = nullptr;
// The frame class's scope, where each awaiter member is declared as it is
// added (`declare_awaiter_member`). Set and cleared with the above.
Scope* coro_frame_scope_for_spill = nullptr;
// [class.temporary]/4 — the awaiter of a `co_await` / `co_yield` is a
// temporary of the full-expression that holds it: it lives in its
// `__awaiter_K` member across the suspension and is destroyed where that
// full-expression ends. While `rewrite_co_constructs` rewrites a statement
// whose end it can name (an expression statement, a declaration, a whole
// `co_await` / `co_yield` statement), `coro_awaiter_ends` collects the
// members the statement's suspensions construct, in construction order;
// each gets a liveness flag (`__alive___awaiter_K`, raised by
// `build_spilled_protocol` after the store, as `add_liveness_flags` does
// for a local), and the statement is followed by their ends in reverse
// order. `coro_awaiter_flagged` lists the function's flagged awaiters for
// the unwind entry, which destroys one a `destroy()` or an exception at its
// suspension leaves alive. Null elsewhere (an `if` / loop condition, a
// `co_return` operand, the initial and final suspends): those awaiters are
// not destroyed, as before.
std::vector<std::string_view>* coro_awaiter_ends = nullptr;
std::vector<std::string_view> coro_awaiter_flagged;
const Scope* coro_user_body_scope = nullptr;
// The resume function's scope: a spilled local is already
// `__frame->member` when the awaiter is typed, and `__frame` is the
// resume function's parameter, invisible from the user-body scope.
const Scope* coro_resume_scope = nullptr;

// The type of an operand in the rewritten body: from the user-body scope
// (its parameters are still the ramp's names), else from the resume
// function's (a spilled local reads through `__frame`).
NodePtr infer_operand_type(const Node& e, SymbolTable& st) {
    if (NodePtr t = infer_type(e, st, coro_user_body_scope)) return t;
    if (coro_resume_scope) return infer_type(e, st, coro_resume_scope);
    return nullptr;
}

// The coroutine's promise class (null when `resolve_promise_class`
// cannot name it) and how the `yield_value` awaiter's `await_suspend`
// result is read. Set and cleared by `process_funcdef` with the two
// above.
const Declaration* coro_promise_cls = nullptr;
AwaitSuspend yield_suspend;
// #2993 — the declared return type of `yield_value`, when a selected
// `operator co_await` makes the `co_yield` awaiter of its result
// ([expr.yield]/1, [expr.await]/3.3); null otherwise. Set and cleared
// with the above.
const Node* yield_operator_operand = nullptr;


// A type node with its references and cv-qualifiers peeled.
const Node* strip_ref_cv(const Node* t) {
    while (t && (t->kind == NodeKind::ReferenceType
                 || t->kind == NodeKind::QualifiedType)
           && !t->children.empty()) {
        t = t->children[0].get();
    }
    return t;
}

// The scope a class declaration's members live in.
const Scope* class_member_scope(SymbolTable& st, const Declaration* cls) {
    if (!cls) return nullptr;
    if (cls->introduced_scope) return cls->introduced_scope;
    return cls->ast_node ? st.scope_for(cls->ast_node) : nullptr;
}

// The declarations of `name` in the scope of class `cls` and, when it
// declares none, in its bases' ([class.member.lookup]/4-5): a promise type
// or an awaiter takes its members from a base as often as not. Empty when
// the name is unknown, when two bases each have one (an ambiguity this
// does not judge), and when a base is a class template of which not
// exactly one instance is that base.
std::vector<const Declaration*> class_member_decls(SymbolTable& st, const Declaration* cls,
                                                   std::string_view name, int depth = 0) {
    std::vector<const Declaration*> out;
    const Scope* s = class_member_scope(st, cls);
    if (!s || depth > 16) return out;
    if (const auto* hits = s->find_direct(name); hits && !hits->empty()) {
        out.assign(hits->begin(), hits->end());
        return out;
    }
    if (s->owning_decl) cls = s->owning_decl;
    for (const Declaration* b : cls->bases) {
        if (!b) return {};
        if (b->is_template) {
            // `struct promise_type : TB<int>` records the primary (CB-211).
            std::vector<Scope*> instances;
            class_template_base_instance_scopes(cls, b, instances);
            if (instances.size() != 1 || !instances[0]->owning_decl
                || instances[0]->owning_decl == b)
                return {};
            b = instances[0]->owning_decl;
        }
        std::vector<const Declaration*> in_base = class_member_decls(st, b, name, depth + 1);
        if (in_base.empty()) continue;
        if (!out.empty()) return {};
        out = std::move(in_base);
    }
    return out;
}

// The functions named `name` among the members of class `cls`, inherited
// ones included (`class_member_decls`).
std::vector<const Declaration*> class_functions(SymbolTable& st, const Declaration* cls,
                                                std::string_view name) {
    std::vector<const Declaration*> out;
    for (const Declaration* d : class_member_decls(st, cls, name))
        if (d && d->kind == DeclKind::Function) out.push_back(d);
    return out;
}

// Is `e` the call `call_template_await_transform` makes?
bool is_await_transform_call(const Node& e) {
    if (e.kind != NodeKind::CallExpr || e.children.empty() || !e.children[0]
        || e.children[0]->kind != NodeKind::MemberAccess || e.children[0]->children.empty())
        return false;
    const Node* obj = e.children[0]->children[0].get();
    return obj && obj->kind == NodeKind::NamedCast && obj->children.size() >= 2
           && obj->children[1] && obj->children[1]->text == "__cpplet_promise";
}

// Is the operand `e` of a `co_return` an expression of type `void`? Its
// type says so (through aliases); a `throw` is one ([expr.throw]/1). Where
// the type is not known, the promise does: one that declares `return_void`
// and no `return_value` takes no other operand ([stmt.return.coroutine]/2).
bool co_return_operand_is_void(SymbolTable& st, const Node& e) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1 && e.children[0])
        return co_return_operand_is_void(st, *e.children[0]);
    if (e.kind == NodeKind::ThrowExpr) return true;
    if (NodePtr t = infer_operand_type(e, st)) {
        const Node* v = t.get();
        for (int hop = 0; v && v->kind != NodeKind::ReferenceType && hop < 8; ++hop) {
            if (v->kind == NodeKind::QualifiedType && !v->children.empty())
                v = v->children[0].get();
            else if (v->kind == NodeKind::BuiltinType)
                return v->keyword_id == KeywordId::Void;
            else
                v = value_category::alias_hop_through_pin(v);
        }
        return false;
    }
    return e.kind != NodeKind::InitList
           && !class_functions(st, coro_promise_cls, "return_void").empty()
           && class_functions(st, coro_promise_cls, "return_value").empty();
}

// The parameter list of the function `d` declares (through a
// `DeclModifierList` wrapper), or null.
const Node* function_param_list(const Declaration& d) {
    const Node* fn = d.ast_node;
    if (fn && fn->kind == NodeKind::DeclModifierList && !fn->children.empty())
        fn = fn->children.back().get();
    if (!fn || (fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::FuncDecl)
        || fn->children.size() < 3 || !fn->children[2]
        || fn->children[2]->kind != NodeKind::ParamList) {
        return nullptr;
    }
    return fn->children[2].get();
}

// The ParamDecls of `params`, in order.
std::vector<const Node*> param_decls(const Node& params) {
    std::vector<const Node*> out;
    for (const NodePtr& p : params.children)
        if (p && p->kind == NodeKind::ParamDecl) out.push_back(p.get());
    return out;
}

// A type node with its pinned alias hops followed (`using B = bool;`,
// `using handle = std::coroutine_handle<P>;`), references and cv peeled.
// The same, keeping a reference.
const Node* strip_cv_alias(const Node* t) {
    for (int hop = 0; t && hop < 16; ++hop) {
        if (t->kind == NodeKind::QualifiedType && !t->children.empty() && t->children[0]) {
            t = t->children[0].get();
            continue;
        }
        const Node* target = value_category::alias_hop_through_pin(t);
        if (!target) break;
        t = target;
    }
    return t;
}
const Node* strip_ref_cv_alias(const Node* t) {
    t = strip_ref_cv(t);
    for (int hop = 0; t && hop < 8; ++hop) {
        const Node* target = value_category::alias_hop_through_pin(t);
        if (!target) break;
        t = strip_ref_cv(target);
    }
    return t;
}

// A function's declared return type `rt` as the type of the awaiter it
// yields, or null when it is still a placeholder (`auto`,
// `decltype(auto)`) the caller must infer instead.
const Node* declared_awaiter_type(const Node* rt) {
    const Node* core = strip_ref_cv(rt);
    if (!core) return nullptr;
    if (core->kind == NodeKind::BuiltinType
        && core->keyword_id == KeywordId::Auto) return nullptr;
    if (core->kind == NodeKind::DecltypeExpr) return nullptr;
    return rt;
}

// [expr.await]/5.1 — the `await_suspend` the awaiter of type
// `awaiter_type` declares: its return type `void`, `bool`, or a class (a
// `coroutine_handle`), and the handle class its one parameter names
// when that is a `coroutine_handle<P>` with a promise type `P` (one with
// a `from_address`, and an argument other than none or `void`). Every
// overload must agree; anything this cannot read (an unknown class, a
// deduced `auto` return) keeps the protocol's historical shape — `Void`,
// and the frame pointer as the handle.
AwaitSuspend await_suspend_result(SymbolTable& st, const Node* awaiter_type,
                                  const Scope* scope) {
    const Node* t = strip_ref_cv(awaiter_type);
    if (!t) return {};
    const Declaration* cls = class_decl_for_type(*t, st, scope, nullptr);
    bool have = false;
    AwaitSuspend shape;
    for (const Declaration* d : class_functions(st, cls, "await_suspend")) {
        const Node* rt = strip_ref_cv_alias(value_category::decl_return_slot(*d));
        if (!rt) return {};
        AwaitSuspend k;
        if (rt->kind == NodeKind::BuiltinType) {
            if (rt->keyword_id == KeywordId::Void) k.result = SuspendResult::Void;
            else if (rt->keyword_id == KeywordId::Bool) k.result = SuspendResult::Bool;
            else return {};
        } else if (rt->kind == NodeKind::NameRef
                   || rt->kind == NodeKind::QualifiedName
                   || rt->kind == NodeKind::TemplateId) {
            k.result = SuspendResult::Handle;
        } else {
            return {};
        }
        if (const Node* params = function_param_list(*d)) {
            std::vector<const Node*> ps = param_decls(*params);
            const Node* pt = ps.size() == 1 && !ps[0]->children.empty()
                ? strip_ref_cv_alias(ps[0]->children[0].get()) : nullptr;
            const Node* args = pt && pt->kind == NodeKind::TemplateId
                && pt->children.size() >= 2 ? pt->children[1].get() : nullptr;
            const bool promise_arg = args && args->children.size() == 1
                && args->children[0]
                && !(args->children[0]->kind == NodeKind::BuiltinType
                     && args->children[0]->keyword_id == KeywordId::Void);
            if (promise_arg
                && !class_functions(
                        st, class_decl_for_type(*pt, st, d->owning_scope, nullptr),
                        "from_address").empty()) {
                k.handle_class = pt;
            }
        }
        if (have && (k.result != shape.result
                     || (k.handle_class == nullptr) != (shape.handle_class == nullptr))) {
            return {};
        }
        shape = k;
        have = true;
    }
    return shape;
}

// [expr.await]/3.3 — `o` is `operator co_await` applied to `a` when
// overload resolution over the operator functions for the argument `a`
// finds a viable one, and `a` otherwise. The candidates read here are
// the ones whose viability needs no conversion: the one member `operator
// co_await()` the class `C` of `a` declares, else the one non-member
// `operator co_await(C)` that ordinary lookup from the coroutine, the
// class's own namespace or its hidden friends (the ADL set) find. A
// template, ref-qualified member overloads, a base-class parameter or
// more than one viable non-member decides nothing, and `a` stays the
// awaiter; a non-member is not weighed against a member. On a selection
// the awaiter's type becomes the operator's declared return type.
NodePtr apply_operator_co_await(SymbolTable& st, NodePtr a,
                                NodePtr& awaiter_type, const Node& src,
                                const Scope* from = nullptr) {
    const Node* at = strip_ref_cv(awaiter_type.get());
    if (!at || !a) return a;
    const Declaration* cls = class_decl_for_type(*at, st, coro_user_body_scope,
                                                 nullptr);
    if (!cls) return a;
    static constexpr std::string_view kName = "operator co_await";
    // Is `d`'s one parameter of the class of `a`?
    auto takes_class = [&](const Declaration& d) {
        const Node* params = function_param_list(d);
        if (!params) return false;
        std::vector<const Node*> ps = param_decls(*params);
        if (ps.size() != 1 || ps[0]->children.empty() || !ps[0]->children[0])
            return false;
        const Node* pt = strip_ref_cv(ps[0]->children[0].get());
        return pt && class_decl_for_type(*pt, st, d.owning_scope, nullptr) == cls;
    };
    std::vector<const Declaration*> members;
    std::vector<const Declaration*> free_fns;
    for (const Declaration* d : class_functions(st, cls, kName)) {
        if (d->is_template) return a;
        const Node* params = function_param_list(*d);
        if (params && param_decls(*params).empty()) members.push_back(d);
    }
    if (members.empty()) {
        std::vector<const Declaration*> seen;
        auto consider = [&](const Declaration* d) {
            if (!d || d->kind != DeclKind::Function || d->is_template) return;
            for (const Declaration* s : seen) if (s == d) return;
            seen.push_back(d);
            if (takes_class(*d)) free_fns.push_back(d);
        };
        LookupRequest req;
        req.path.push_back(kName);
        req.from_scope = const_cast<Scope*>(from ? from : coro_user_body_scope);
        if (req.from_scope) {
            for (const Declaration* d : lookup(st, req).candidates) consider(d);
        }
        if (cls->owning_scope) {
            if (const auto* hits = cls->owning_scope->find_direct(kName)) {
                for (const Declaration* d : *hits) consider(d);
            }
        }
        // A friend DEFINED in the class (a hidden friend) is found only
        // by ADL on it ([basic.lookup.argdep]/4).
        for (const Declaration* d : cls->hidden_friends) {
            if (d && d->name == kName) consider(d);
        }
    }
    const Declaration* pick = nullptr;
    NodePtr o;
    if (members.size() == 1 && free_fns.empty()) {
        pick = members[0];
        auto callee = make_member_access(std::move(a), kName, src);
        callee->children[1]->resolved_decl = const_cast<Declaration*>(pick);
        o = make_call(std::move(callee), {}, src);
    } else if (members.empty() && free_fns.size() == 1) {
        pick = free_fns[0];
        auto callee = make_name_ref(kName, src);
        callee->resolved_decl = const_cast<Declaration*>(pick);
        std::vector<NodePtr> args;
        args.push_back(std::move(a));
        o = make_call(std::move(callee), std::move(args), src);
    } else {
        return a;
    }
    const Node* rt = declared_awaiter_type(value_category::decl_return_slot(*pick));
    awaiter_type = rt ? deep_copy(*rt) : infer_operand_type(*o, st);
    return o;
}

// `T&` over a copy of `t` (stamped: an unstamped ReferenceType is
// undefined, CLAUDE.md).
NodePtr make_lvalue_ref_type(const Node& t, const Node& src) {
    auto ref = make_node(NodeKind::ReferenceType, src);
    ref->punct_id = PunctuatorId::Amp;
    ref->children.push_back(deep_copy(t));
    return ref;
}

// Build the suspend-protocol statement sequence for ONE `co_yield V` /
// `co_await E` node, consuming its operand. Returns empty when the
// node has no operand or the protocol can't be built; otherwise the
// LAST statement is always `<awaiter>.await_resume();`, so a caller
// that needs the awaited *value* (the embedded forms below) can pop it
// and reuse the call expression in the co_* node's place.
// `__frame->__alive_<field> = 1;` after the store that constructs the
// awaiter member `field` of a statement whose end is known
// (`coro_awaiter_ends`), declaring the flag on first use; null for an
// awaiter held by reference, or outside such a statement.
NodePtr track_awaiter(SymbolTable& st, Declaration* frame_decl, std::string_view field,
                      const Node& src) {
    if (!coro_awaiter_ends || !coro_frame_body_for_spill) return nullptr;
    const Node* member = nullptr;
    for (const NodePtr& m : coro_frame_body_for_spill->children)
        if (m && m->kind == NodeKind::VarDecl && m->children.size() >= 2 && m->children[1]
            && m->children[1]->text == field)
            member = m.get();
    if (!member || !member->children[0]
        || member->children[0]->kind == NodeKind::ReferenceType)
        return nullptr;
    std::string_view flag = st.intern("__alive_" + std::string(field));
    if (std::find(coro_awaiter_flagged.begin(), coro_awaiter_flagged.end(), field)
        == coro_awaiter_flagged.end()) {
        auto vd = make_node(NodeKind::VarDecl, *member);
        auto int_t = make_node(NodeKind::BuiltinType, *member);
        int_t->keyword_id = KeywordId::Int;
        vd->children.push_back(std::move(int_t));
        vd->children.push_back(make_name_ref(flag, *member));
        vd->children.push_back(make_state_value(0, *member));
        Node& vd_ref = *vd;
        coro_frame_body_for_spill->children.push_back(std::move(vd));
        if (coro_frame_scope_for_spill && !coro_frame_scope_for_spill->find_direct(flag))
            st.make_declaration(flag, DeclKind::Variable, coro_frame_scope_for_spill, &vd_ref)
                ->location = member->start_loc;
        coro_awaiter_flagged.push_back(field);
    }
    coro_awaiter_ends->push_back(field);
    auto assign = make_node(NodeKind::BinaryOp, src);
    assign->punct_id = PunctuatorId::Assign;
    assign->children.push_back(make_arrow_access(frame_ref(frame_decl, src), flag, src));
    assign->children.push_back(make_state_value(1, src));
    return make_expr_stmt(std::move(assign), src);
}

// Declare the awaiter member `fld` just added to the frame class body in
// the frame class's scope, as `spill_locals` declares a local's member:
// the awaited value of a nested `co_await` (`co_await co_await o;`, `co_yield
// co_await a;`) is `__frame->__awaiter_K.await_resume()`, which the outer
// suspension can only spill (one evaluation of it, not three) once
// `infer_type` can follow that member access.
void declare_awaiter_member(SymbolTable& st, std::string_view fld) {
    Scope* fs = coro_frame_scope_for_spill;
    if (!fs || !coro_frame_body_for_spill || coro_frame_body_for_spill->children.empty()
        || fs->find_direct(fld))
        return;
    Node* m = coro_frame_body_for_spill->children.back().get();
    if (!m || m->kind != NodeKind::VarDecl) return;
    st.make_declaration(fld, DeclKind::Variable, fs, m)->location = m->start_loc;
}

// ---- Temporaries of an expression that holds a suspension point ----------
//
// #3284 — [class.temporary]/4, [intro.execution]/5: a temporary of the
// full-expression a `co_await` / `co_yield` is in lives until that
// full-expression ends, across the suspension. The operand (and an operand
// sequenced before it) becomes a statement of its own in front of the
// suspend protocol, so a temporary in it died there, before
// `await_suspend`: `co_await A{L(1).id}` ended `L(1)` early, and an awaiter
// that refers to one (`co_await X{}` with `A& X::operator co_await()`, `Aw
// f(const S&)` called with `S(1)`) named a released object. A temporary an
// object expression or a reference parameter binds is therefore built in a
// frame member first, and named there; it ends with the statement's
// awaiters, in reverse order of construction (`track_awaiter`).
//
// Only what is proved is moved: a class prvalue whose type is known, bound
// by a member access, an implicit object parameter or a reference parameter
// (or an aggregate's reference member), and a temporary the conversion to
// such a parameter makes (`temporary_type`). A by-value parameter is no
// temporary of this kind, and nothing evaluated only
// conditionally, or sequenced after a side effect that stays behind, moves.
const Declaration* class_named_by(SymbolTable& st, const Node* t, const Scope* at);
bool binds_converted_class_temporary(SymbolTable& st, const Node* from, const Node* to,
                                     const Scope* at);
bool names_enum(const Node* t);
bool is_prvalue_init(const Node& e);
NodePtr operand_or_declared_type(const Node& e, SymbolTable& st);
std::string_view frame_member_named(const Node* e);
int coro_temporary_counter = 0;   // reset by `process_funcdef`
struct OperandTemporaries {
    SymbolTable& st;
    Declaration* frame_decl;
    std::vector<NodePtr>& pre;
    // A side effect that stays in the expression precedes this point.
    bool blocked = false;
    // So does the read of an object.
    bool loaded = false;

    // The functions `call` may run, or none when they are not known.
    std::vector<const Declaration*> callees(const Node& call) const {
        const Node& callee = *call.children[0];
        const Declaration* d = call.resolved_decl ? call.resolved_decl : callee.resolved_decl;
        if (!d && callee.kind == NodeKind::MemberAccess && callee.children.size() >= 2
            && callee.children[1])
            d = callee.children[1]->resolved_decl;
        if (d) return d->kind == DeclKind::Function ? std::vector<const Declaration*>{d}
                                                    : std::vector<const Declaration*>{};
        // The protocol's own calls on the promise.
        if (callee.kind == NodeKind::MemberAccess && callee.children.size() >= 2
            && callee.children[1]
            && frame_member_named(callee.children[0].get()) == "promise"
            && (callee.children[1]->text == "yield_value"
                || callee.children[1]->text == "await_transform")) {
            auto fns = class_functions(st, coro_promise_cls, callee.children[1]->text);
            for (const Declaration* f : fns) if (f->is_template) return {};
            return fns;
        }
        return {};
    }

    // The types the arguments of one candidate are bound to, in order; null
    // for one that cannot be read.
    using Slots = std::vector<const Node*>;

    static Slots parameter_slots(const Node& param_list) {
        Slots out;
        for (const Node* p : param_decls(param_list))
            out.push_back(p->is_pack || p->children.empty() ? nullptr : p->children[0].get());
        return out;
    }

    // The type of the temporary the parameter `i` of a call with `n`
    // arguments is bound to when it is given `arg`, or null when it is not
    // provably bound to one: every candidate takes the class prvalue `arg`
    // by a reference to its class or a base of it, or the one candidate
    // takes a reference to another type `arg` converts to ([dcl.init.ref]
    // /5.4: `const int&` given `5`, `const std::string&` given `"abc"`).
    NodePtr temporary_type(const std::vector<Slots>& candidates, std::size_t i, std::size_t n,
                           const Node& arg) const {
        const Scope* at = coro_user_body_scope;
        std::vector<const Node*> targets;
        for (const Slots& c : candidates) {
            if (c.size() < n) continue;
            if (i >= c.size() || !c[i] || c[i]->kind != NodeKind::ReferenceType
                || c[i]->children.empty() || !c[i]->children[0])
                return nullptr;
            targets.push_back(c[i]->children[0].get());
        }
        if (targets.empty()) return nullptr;
        NodePtr t;
        if (const Declaration* cls = prvalue_class(arg, t)) {
            bool direct = true;
            for (const Node* target : targets) {
                const Node* core = strip_ref_cv_alias(target);
                const Declaration* to = core ? class_named_by(st, core, at) : nullptr;
                if (!to || (to != cls && !is_derived_from(cls, to))) direct = false;
            }
            if (direct) return t;
        }
        if (targets.size() != 1) return nullptr;
        const Node* target = targets[0];
        while (target->kind == NodeKind::QualifiedType && !target->children.empty()
               && target->children[0])
            target = target->children[0].get();
        const Node* core = strip_ref_cv_alias(target);
        if (!core || type_has_auto_placeholder(*core)) return nullptr;
        auto scalar = [&](const Node* x) {
            return x && ((x->kind == NodeKind::BuiltinType && x->keyword_id != KeywordId::Void
                          && x->keyword_id != KeywordId::Auto)
                         || x->kind == NodeKind::PointerType || names_enum(x));
        };
        const bool to_scalar = scalar(core);
        const Declaration* to_cls = to_scalar ? nullptr : class_named_by(st, core, at);
        if (!to_scalar && !to_cls) return nullptr;
        if (arg.kind == NodeKind::StringLit) return to_cls ? deep_copy(*target) : nullptr;
        NodePtr from_t = operand_or_declared_type(arg, st);
        const Node* from = from_t ? strip_ref_cv_alias(from_t.get()) : nullptr;
        if (!from) return nullptr;
        bool converts = binds_converted_class_temporary(st, from, core, at);
        if (!converts && scalar(from))
            converts = to_cls || is_prvalue_init(arg)
                       || (from->kind == NodeKind::BuiltinType
                           && core->kind == NodeKind::BuiltinType
                           && (from->keyword_id != core->keyword_id
                               || builtin_identity_modifiers(from->keyword_id,
                                                             from->type_modifiers)
                                      != builtin_identity_modifiers(core->keyword_id,
                                                                    core->type_modifiers)));
        return converts ? deep_copy(*target) : nullptr;
    }

    // What `cls(…)` / `cls{…}` binds its arguments to: the parameters of
    // each constructor but for a copy or move constructor (its argument
    // would be a `cls`), or an aggregate's members in order. None when the
    // class has a member this cannot read as either, or bases without
    // constructors.
    std::vector<Slots> construction_slots(const Declaration& cls) const {
        std::vector<Slots> out;
        Slots members;
        bool has_constructor = false;
        const Node* body = nullptr;
        if (cls.ast_node)
            for (const NodePtr& c : cls.ast_node->children)
                if (c && c->kind == NodeKind::ClassBody) body = c.get();
        if (!body) return {};
        for (const NodePtr& m : body->children) {
            const Node* c = m.get();
            bool is_static = false;
            if (c && c->kind == NodeKind::DeclModifierList && !c->children.empty()) {
                for (const NodePtr& k : c->children)
                    if (k && k->kind == NodeKind::TokenKw && k->keyword_id == KeywordId::Static)
                        is_static = true;
                c = c->children.back().get();
            }
            if (!c) continue;
            if (c->kind == NodeKind::TemplateDecl && !c->children.empty()
                && c->children.back()
                && (c->children.back()->kind == NodeKind::CtorDef
                    || c->children.back()->kind == NodeKind::CtorDecl
                    || c->children.back()->kind == NodeKind::DeclModifierList))
                return {};
            if (c->kind == NodeKind::UsingDecl) return {};
            if (c->kind == NodeKind::VarDecl && !is_static)
                members.push_back(c->children.empty() ? nullptr : c->children[0].get());
            if (c->kind != NodeKind::CtorDef && c->kind != NodeKind::CtorDecl) continue;
            has_constructor = true;
            if (c->children.size() < 2 || !c->children[1]
                || c->children[1]->kind != NodeKind::ParamList)
                return {};
            Slots ps = parameter_slots(*c->children[1]);
            if (ps.size() == 1 && ps[0]) {
                const Node* t = strip_ref_cv_alias(ps[0]);
                if (t && class_named_by(st, t, coro_user_body_scope) == &cls) continue;
            }
            out.push_back(std::move(ps));
        }
        if (!has_constructor && cls.bases.empty()) out.push_back(std::move(members));
        return out;
    }

    // `x = v`, `x += v`, `++x`, `x--` and the like.
    static bool is_mutation(const Node& n) {
        if (n.kind == NodeKind::PostfixUnaryOp) return true;
        if (n.kind != NodeKind::UnaryOp && n.kind != NodeKind::BinaryOp) return false;
        switch (n.punct_id) {
            case PunctuatorId::PlusPlus: case PunctuatorId::MinusMinus:
            case PunctuatorId::Assign: case PunctuatorId::PlusAssign:
            case PunctuatorId::MinusAssign: case PunctuatorId::StarAssign:
            case PunctuatorId::SlashAssign: case PunctuatorId::PercentAssign:
            case PunctuatorId::AmpAssign: case PunctuatorId::PipeAssign:
            case PunctuatorId::CaretAssign: case PunctuatorId::LeftShiftAssign:
            case PunctuatorId::RightShiftAssign:
                return true;
            default:
                return false;
        }
    }
    // Does evaluating `e` leave alone what an expression before it has read?
    // Only the forms listed here are seen to: built-in operators on scalars,
    // names, literals, and the construction of a class whose constructors do
    // no more. Whatever may run a function — an overloaded operator, a
    // conversion of a class operand, a copy, `new`, a call — does not count.
    // `e` stands for its object here; `converts_quietly` is about its value.
    bool is_harmless(const Node& e, int depth = 0) const {
        const auto child = [&](std::size_t i) {
            return i < e.children.size() ? e.children[i].get() : nullptr;
        };
        const auto scalar = [&](std::size_t i) {
            return child(i) && is_harmless_scalar(*child(i), depth);
        };
        switch (e.kind) {
            case NodeKind::IntegerLit: case NodeKind::FloatLit: case NodeKind::CharLit:
            case NodeKind::BoolLit: case NodeKind::NullPtrLit: case NodeKind::StringLit:
                return e.ud_suffix.empty();
            case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::ThisExpr:
            case NodeKind::SizeofExpr: case NodeKind::NoexceptExpr:
                return true;
            case NodeKind::ParenExpr:
                return e.children.size() == 1 && child(0) && is_harmless(*child(0), depth);
            case NodeKind::MemberAccess:
                if (!frame_member_named(&e).empty()) return true;
                return e.punct_id == PunctuatorId::Dot ? child(0) && is_harmless(*child(0), depth)
                                                       : scalar(0);
            case NodeKind::SubscriptExpr: {
                if (e.resolved_decl || e.children.size() != 2 || !child(0)) return false;
                NodePtr t = operand_or_declared_type(*child(0), st);
                const Node* core = t ? strip_ref_cv_alias(t.get()) : nullptr;
                return core
                       && (core->kind == NodeKind::PointerType
                           || core->kind == NodeKind::ArrayType)
                       && is_harmless(*child(0), depth) && scalar(1);
            }
            case NodeKind::UnaryOp:
                if (e.resolved_decl || is_mutation(e) || !child(0)) return false;
                return e.punct_id == PunctuatorId::Amp ? is_harmless(*child(0), depth) : scalar(0);
            case NodeKind::BinaryOp:
                return !e.resolved_decl && !is_mutation(e) && scalar(0) && scalar(1);
            case NodeKind::TernaryExpr:
                return scalar(0) && scalar(1) && scalar(2);
            case NodeKind::NamedCast:
                return e.keyword_id == KeywordId::StaticCast && child(0) && child(1)
                       && converts_quietly(*child(0), *child(1), depth);
            case NodeKind::CallExpr: {
                const Node* args = child(1);
                const Node* target = value_category::functional_cast_target(e);
                if (target && target->kind == NodeKind::BuiltinType)
                    return args->children.size() <= 1
                           && (args->children.empty()
                               || (args->children[0]
                                   && converts_quietly(*target, *args->children[0], depth)));
                const Declaration* d = e.resolved_decl;
                // `B<int>{5}`: the call has no pin, its template-id names a class.
                if (!d && target) d = class_named_by(st, target, coro_user_body_scope);
                return d && d->kind == DeclKind::Type && constructs_quietly(*d, args, depth);
            }
            default:
                return false;
        }
    }
    bool is_scalar(const Node* core) const {
        return core && !type_has_auto_placeholder(*core)
               && ((core->kind == NodeKind::BuiltinType && core->keyword_id != KeywordId::Void
                    && core->keyword_id != KeywordId::Auto)
                   || core->kind == NodeKind::PointerType || names_enum(core));
    }
    // The type of the scalar `e` is, or null.
    NodePtr scalar_type(const Node& e) const {
        NodePtr t = operand_or_declared_type(e, st);
        const Node* core = t ? strip_ref_cv_alias(t.get()) : nullptr;
        return is_scalar(core) ? deep_copy(*core) : nullptr;
    }
    bool is_harmless_scalar(const Node& e, int depth) const {
        return is_harmless(e, depth)
               && (e.kind == NodeKind::StringLit || e.kind == NodeKind::NullPtrLit
                   || scalar_type(e));
    }
    // The same of initializing an object or a reference of type `to` with `e`.
    bool converts_quietly(const Node& to, const Node& e, int depth) const {
        const Node* core = strip_cv_alias(&to);
        const bool reference = core && core->kind == NodeKind::ReferenceType;
        if (reference)
            core = core->children.empty() ? nullptr
                                          : strip_ref_cv_alias(core->children[0].get());
        if (!core) return false;
        if (is_scalar(core)) {
            if (e.kind != NodeKind::InitList) return is_harmless_scalar(e, depth);
            return e.children.empty()
                   || (e.children.size() == 1 && e.children[0]
                       && e.children[0]->kind != NodeKind::InitList
                       && is_harmless_scalar(*e.children[0], depth));
        }
        const Declaration* cls = class_named_by(st, core, coro_user_body_scope);
        if (!cls) return false;
        if (e.kind == NodeKind::InitList) return constructs_quietly(*cls, &e, depth);
        NodePtr t;
        const Declaration* from = prvalue_class(e, t);
        if (!from && reference) {
            t = operand_or_declared_type(e, st);
            const Node* c = t ? strip_ref_cv_alias(t.get()) : nullptr;
            from = c ? class_named_by(st, c, coro_user_body_scope) : nullptr;
        }
        // Another class converts; an object of this one is copied or moved.
        return from && (from == cls || (reference && is_derived_from(from, cls)))
               && is_harmless(e, depth);
    }
    // The same of constructing a `cls` from `args`.
    bool constructs_quietly(const Declaration& cls, const Node* args, int depth) const {
        const Node* body = nullptr;
        if (cls.ast_node && cls.ast_node->kind == NodeKind::ClassDecl)
            for (const NodePtr& c : cls.ast_node->children)
                if (c && c->kind == NodeKind::ClassBody) body = c.get();
        if (!body || !cls.bases.empty() || depth > 3) return false;
        const std::size_t n = args ? args->children.size() : 0;
        if (n == 1 && args->children[0]) {
            NodePtr t;
            // Elided ([dcl.init.general]/16.6.1).
            if (prvalue_class(*args->children[0], t) == &cls)
                return is_harmless(*args->children[0], depth);
        }
        bool viable = n == 0;
        for (const Slots& c : construction_slots(cls)) {
            if (c.size() < n) continue;
            viable = true;
            for (std::size_t i = 0; i < n; ++i)
                if (!c[i] || !args->children[i]
                    || !converts_quietly(*c[i], *args->children[i], depth))
                    return false;
        }
        if (!viable) return false;
        std::unordered_map<std::string_view, const Node*> members;
        std::vector<const Node*> ctors;
        for (const NodePtr& m : body->children) {
            const Node* c = m.get();
            if (c && c->kind == NodeKind::DeclModifierList && !c->children.empty())
                c = c->children.back().get();
            if (!c) continue;
            if (c->kind == NodeKind::CtorDecl || c->kind == NodeKind::TemplateDecl
                || c->kind == NodeKind::UsingDecl)
                return false;
            if (c->kind == NodeKind::CtorDef) ctors.push_back(c);
            if (c->kind != NodeKind::VarDecl) continue;
            const Node* t = c->children.empty() ? nullptr : strip_cv_alias(c->children[0].get());
            if (!t || (!is_scalar(t) && t->kind != NodeKind::ReferenceType)
                || c->children.size() < 2 || !c->children[1])
                return false;
            if (c->children.size() > 2 && c->children[2]
                && !converts_quietly(*c->children[0], *c->children[2], depth + 1))
                return false;
            members.emplace(c->children[1]->text, c->children[0].get());
        }
        for (const Node* c : ctors)
            for (const NodePtr& part : c->children)
                if (part && !constructor_part_is_harmless(*part, members, depth + 1)) return false;
        return true;
    }
    bool constructor_part_is_harmless(
        const Node& part, const std::unordered_map<std::string_view, const Node*>& members,
        int depth) const {
        switch (part.kind) {
            case NodeKind::NameRef: case NodeKind::NoexceptSpec:
                return true;
            case NodeKind::ParamList:
                for (const Node* p : param_decls(part))   // default arguments
                    if (p->children.size() > 2 && p->children[2]
                        && !converts_quietly(*p->children[0], *p->children[2], depth))
                        return false;
                return true;
            case NodeKind::MemInitList:
                for (const NodePtr& m : part.children) {
                    if (!m || m->children.size() != 2 || !m->children[0] || !m->children[1])
                        return false;
                    const auto to = members.find(m->children[0]->text);
                    const Node& from = *m->children[1];
                    if (to == members.end() || from.children.size() > 1) return false;
                    if (!from.children.empty()
                        && (!from.children[0]
                            || !converts_quietly(*to->second, *from.children[0], depth)))
                        return false;
                }
                return true;
            case NodeKind::Block:
                for (const NodePtr& c : part.children)
                    if (c && c->kind != NodeKind::EmptyStmt) return false;
                return true;
            default:
                return false;
        }
    }

    // The class prvalue `e` names, or null.
    const Declaration* prvalue_class(const Node& e, NodePtr& type) const {
        if (e.kind == NodeKind::CoAwaitExpr || !is_prvalue_init(e)) return nullptr;
        NodePtr t = operand_or_declared_type(e, st);
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) {
            NodePtr inner = std::move(t->children[0]);
            t = std::move(inner);
        }
        const Declaration* d =
            t ? class_named_by(st, t.get(), coro_user_body_scope) : nullptr;
        if (d) type = std::move(t);
        return d;
    }

    // `e`, already walked, initializes the temporary of type `t` a
    // reference binds: it moves to a frame member of its own. `was_blocked`
    // / `was_loaded` are the states before `e`.
    // With `parameter`, `e` initializes the by-value parameter itself
    // ([expr.call]/7), which the callee is given (ast.h `is_init_assign`).
    void bind(NodePtr& e, NodePtr t, bool was_blocked, bool was_loaded,
              bool parameter = false) {
        if (was_blocked || !coro_awaiter_ends || !coro_frame_body_for_spill
            || !coro_frame_scope_for_spill || !coro_user_body_scope)
            return;
        if (!t || (was_loaded && !converts_quietly(*t, *e, 0))) return;
        const bool is_class = class_named_by(st, t.get(), coro_user_body_scope) != nullptr;
        const NodePtr at = make_node(NodeKind::EmptyStmt, *e);
        const Node& src = *at;
        const std::string k = std::to_string(++coro_temporary_counter);
        std::string_view fld = st.intern("__temp_" + k);
        std::string_view name = st.intern("__coro_temp_" + k);
        if (!add_awaiter_field(st, coro_frame_body_for_spill, t.get(), fld, src)) return;
        coro_frame_body_for_spill->children.back()->is_init_assign = true;
        declare_awaiter_member(st, fld);
        NodePtr cast_type = deep_copy(*t);
        NodePtr vd = make_var_decl(std::move(t), name, std::move(e), src);
        st.make_declaration(name, DeclKind::Variable, const_cast<Scope*>(coro_user_body_scope),
                            vd.get())
            ->location = src.start_loc;
        auto store = make_node(NodeKind::BinaryOp, src);
        store->punct_id = PunctuatorId::Assign;
        store->is_init_assign = true;
        store->children.push_back(make_arrow_access(frame_ref(frame_decl, src), fld, src));
        store->children.push_back(std::move(vd));
        pre.push_back(make_expr_stmt(std::move(store), src));
        if (is_class)
            if (NodePtr raise = track_awaiter(st, frame_decl, fld, src))
                pre.push_back(std::move(raise));
        auto rr = make_node(NodeKind::ReferenceType, src);
        rr->punct_id = PunctuatorId::LogicalAnd;
        rr->children.push_back(std::move(cast_type));
        auto cast = make_node(NodeKind::NamedCast, src);
        cast->text = st.intern("static_cast");
        cast->keyword_id = KeywordId::StaticCast;
        cast->children.push_back(std::move(rr));
        cast->children.push_back(make_arrow_access(frame_ref(frame_decl, src), fld, src));
        cast->is_init_assign = parameter;
        e = std::move(cast);
        blocked = was_blocked;
        loaded = was_loaded;
    }

    void walk_and_bind(NodePtr& e) {
        const bool was = blocked, was_loaded = loaded;
        walk(*e);
        NodePtr t;
        if (prvalue_class(*e, t)) bind(e, std::move(t), was, was_loaded);
    }

    // Is `e` the same whenever it is evaluated, and without effect?
    static bool is_constant(const Node& e) {
        switch (e.kind) {
            case NodeKind::IntegerLit: case NodeKind::FloatLit: case NodeKind::CharLit:
            case NodeKind::BoolLit: case NodeKind::NullPtrLit: case NodeKind::StringLit:
                return e.ud_suffix.empty();
            case NodeKind::ParenExpr: case NodeKind::UnaryOp: case NodeKind::BinaryOp:
                if (e.resolved_decl || is_mutation(e)
                    || (e.kind == NodeKind::UnaryOp && e.punct_id == PunctuatorId::Star))
                    return false;
                for (const NodePtr& c : e.children)
                    if (c && !is_constant(*c)) return false;
                return true;
            default:
                return e.resolved_decl && e.resolved_decl->kind == DeclKind::Enumerator;
        }
    }
    // Does `e` only name an object (`x`, `x.m`), reading nothing?
    static bool names_object(const Node& e) {
        if (e.kind == NodeKind::NameRef || e.kind == NodeKind::QualifiedName
            || !frame_member_named(&e).empty())   // `x`, spilled
            return true;
        return e.kind == NodeKind::MemberAccess && e.punct_id == PunctuatorId::Dot
               && !e.children.empty() && e.children[0] && names_object(*e.children[0]);
    }

    // An operand whose value is used, and what keeps it when a temporary
    // of a later operand moves in front of the expression.
    struct Earlier {
        NodePtr* slot = nullptr;
        NodePtr type;          // the scalar type its value is saved with
        bool settled = false;  // constant, or saved already
    };
    // `e`, the operand in `slot`, before it is walked. No type when its
    // value cannot be saved.
    Earlier earlier(NodePtr& slot) const {
        Earlier out;
        out.slot = &slot;
        out.settled = is_constant(*slot);
        if (out.settled) return out;
        out.type = scalar_type(*slot);
        return out;
    }
    // The value of `x` goes to a frame member, read before the statement
    // `at` of `pre`; the operand names the member from then on.
    void save(Earlier& x, std::size_t& at) {
        if (x.settled) return;
        x.settled = true;
        const NodePtr here = make_node(NodeKind::EmptyStmt, **x.slot);
        const Node& src = *here;
        std::string_view fld = st.intern("__temp_" + std::to_string(++coro_temporary_counter));
        add_awaiter_field(st, coro_frame_body_for_spill, x.type.get(), fld, src);
        declare_awaiter_member(st, fld);
        auto store = make_node(NodeKind::BinaryOp, src);
        store->punct_id = PunctuatorId::Assign;
        store->children.push_back(make_arrow_access(frame_ref(frame_decl, src), fld, src));
        store->children.push_back(std::move(*x.slot));
        pre.insert(pre.begin() + static_cast<std::ptrdiff_t>(at),
                   make_expr_stmt(std::move(store), src));
        ++at;
        *x.slot = make_arrow_access(frame_ref(frame_decl, src), fld, src);
    }
    bool can_save() const {
        return coro_awaiter_ends && coro_frame_body_for_spill && coro_frame_scope_for_spill;
    }

    // The arguments of a call or a constructor. Those in parentheses are
    // indeterminately sequenced ([expr.call]/8): one with a side effect
    // does not keep the next from moving in front of it. Those in braces
    // are evaluated in order ([dcl.init.list]/4): a scalar one before the
    // one a temporary moves out of is evaluated, and saved, first.
    void walk_arguments(Node& list, const std::vector<Slots>& candidates, bool function) {
        const bool before = blocked;
        const bool loaded_before = loaded;
        bool after = blocked, after_loaded = loaded;
        std::vector<Earlier> done;
        bool all_saveable = can_save();
        for (std::size_t i = 0; i < list.children.size(); ++i) {
            NodePtr& a = list.children[i];
            if (!a) continue;
            if (list.kind == NodeKind::ArgList || all_saveable) {
                blocked = before;
                loaded = loaded_before;
            }
            // The object bound to a reference is named, not read.
            bool by_value = !candidates.empty(), by_reference = !candidates.empty();
            for (const Slots& c : candidates) {
                if (c.size() < list.children.size()) continue;
                const Node* t = i < c.size() && c[i] ? strip_cv_alias(c[i]) : nullptr;
                if (!t || t->kind == NodeKind::ReferenceType) by_value = false;
                if (!t || t->kind != NodeKind::ReferenceType) by_reference = false;
            }
            Earlier x = earlier(a);
            const bool named = by_reference && names_object(*a);
            const std::size_t mark = pre.size();
            const bool was = blocked, was_loaded = loaded;
            walk(*a);
            NodePtr t = temporary_type(candidates, i, list.children.size(), *a);
            bool parameter = false;
            if (!t && function && by_value && candidates.size() == 1) {
                // A class prvalue is the by-value parameter of its class; a
                // glvalue of it initializes one by a copy or a move.
                const Node* slot = strip_cv_alias(candidates[0][i]);
                const Declaration* want = class_named_by(st, slot, coro_user_body_scope);
                const Declaration* cls = want ? prvalue_class(*a, t) : nullptr;
                if (want && !cls && a->kind != NodeKind::InitList) {
                    NodePtr from = operand_or_declared_type(*a, st);
                    const Node* core = from ? strip_ref_cv_alias(from.get()) : nullptr;
                    cls = core ? class_named_by(st, core, coro_user_body_scope) : nullptr;
                    t = deep_copy(*slot);
                }
                parameter = cls && cls == want;
                if (!parameter) t = nullptr;
            }
            bind(a, std::move(t), was, was_loaded, parameter);
            if (pre.size() > mark) {
                std::size_t at = mark;
                for (Earlier& e : done)
                    if (e.type) save(e, at);
            }
            if (named) {
                x.settled = true;
                loaded = was_loaded;
            }
            if (!x.settled && !(by_value && x.type)) {
                x.type = nullptr;
                all_saveable = false;
            }
            done.push_back(std::move(x));
            after = after || blocked;
            after_loaded = after_loaded || loaded;
            if (!all_saveable) {
                blocked = after;
                loaded = after_loaded;
            }
        }
        blocked = after;
        loaded = after_loaded;
    }

    // The operands of the built-in operator `e` in order: the left one is
    // saved ahead of a temporary that moves out of the right one. False,
    // nothing walked, when its value cannot be.
    bool walk_operands(Node& e) {
        Earlier left = earlier(e.children[0]);
        if (!left.settled && !left.type) return false;
        const bool was = blocked, was_loaded = loaded;
        walk(*e.children[0]);
        const bool left_blocked = blocked, left_loaded = loaded;
        blocked = was;
        loaded = was_loaded;
        std::size_t mark = pre.size();
        walk(*e.children[1]);
        if (pre.size() > mark) save(left, mark);
        blocked = blocked || left_blocked;
        loaded = loaded || left_loaded;
        return true;
    }

    void walk(Node& e) {
        switch (e.kind) {
            case NodeKind::LambdaExpr: case NodeKind::SizeofExpr: case NodeKind::NoexceptExpr:
            case NodeKind::DecltypeExpr:
                return;
            case NodeKind::NamedCast:
                if (e.children.size() >= 2 && e.children[1]) walk(*e.children[1]);
                return;
            case NodeKind::ParenExpr: case NodeKind::InitList:
            case NodeKind::SubscriptExpr: case NodeKind::UnaryOp: case NodeKind::BinaryOp:
            case NodeKind::PostfixUnaryOp:
                if (e.kind == NodeKind::BinaryOp && !e.resolved_decl
                    && (e.punct_id == PunctuatorId::LogicalAnd
                        || e.punct_id == PunctuatorId::LogicalOr)) {
                    if (e.children[0]) walk(*e.children[0]);
                    blocked = true;
                    return;
                }
                if (e.kind == NodeKind::BinaryOp && !e.resolved_decl && !is_mutation(e)
                    && e.children.size() == 2 && e.children[0] && e.children[1] && can_save()
                    && walk_operands(e))
                    return;
                for (NodePtr& c : e.children)
                    if (c) walk(*c);
                if (e.resolved_decl || is_mutation(e)) blocked = true;
                return;
            case NodeKind::MemberAccess:
                if (e.children.empty() || !e.children[0]) return;
                if (e.punct_id == PunctuatorId::Dot) walk_and_bind(e.children[0]);
                else {
                    walk(*e.children[0]);
                    loaded = true;
                }
                return;
            case NodeKind::CallExpr: {
                if (e.children.empty() || !e.children[0]) { blocked = true; return; }
                Node* args = e.children.size() > 1 ? e.children[1].get() : nullptr;
                std::vector<Slots> candidates;
                bool function = false;
                if (e.resolved_decl && e.resolved_decl->kind == DeclKind::Type) {
                    NodePtr t;
                    if (const Declaration* cls = prvalue_class(e, t)) {
                        // `S(s)` with an `S` copies or elides: no temporary.
                        NodePtr a;
                        if (args && args->children.size() == 1 && args->children[0]
                            && prvalue_class(*args->children[0], a) == cls) {
                            walk(*args->children[0]);
                            blocked = true;
                            return;
                        }
                        candidates = construction_slots(*cls);
                    }
                } else {
                    // The object `x` of `x.f(…)` is named, not read.
                    const bool was_loaded = loaded;
                    Node& callee = *e.children[0];
                    if (callee.kind == NodeKind::MemberAccess) walk(callee);
                    if (callee.punct_id == PunctuatorId::Dot && !callee.children.empty()
                        && callee.children[0]
                        && (callee.children[0]->kind == NodeKind::NameRef
                            || !frame_member_named(callee.children[0].get()).empty()))
                        loaded = was_loaded;
                    function = true;
                    for (const Declaration* f : callees(e))
                        if (const Node* pl = function_param_list(*f))
                            candidates.push_back(parameter_slots(*pl));
                        else
                            candidates.push_back(Slots(args ? args->children.size() : 0, nullptr));
                }
                if (args) walk_arguments(*args, candidates, function);
                blocked = true;
                return;
            }
            case NodeKind::NameRef: case NodeKind::QualifiedName:
                loaded = true;
                return;
            case NodeKind::IntegerLit: case NodeKind::FloatLit: case NodeKind::CharLit: case NodeKind::BoolLit:
            case NodeKind::StringLit: case NodeKind::NullPtrLit: case NodeKind::ThisExpr:
                return;
            default:
                blocked = true;
                return;
        }
    }
};

// Move the temporaries of `e` that outlive its own statement to the frame:
// their stores go to `pre`. With `whole`, `e` itself is a discarded operand
// (`(L(9), co_await a)`), so a class prvalue there is one of them.
void keep_operand_temporaries(SymbolTable& st, NodePtr& e, Declaration* frame_decl,
                              std::vector<NodePtr>& pre, bool whole) {
    if (!e || !coro_awaiter_ends) return;
    OperandTemporaries t{st, frame_decl, pre};
    if (whole) t.walk_and_bind(e);
    else t.walk(*e);
}

std::vector<NodePtr> build_co_sequence(SymbolTable& st, Node& co,
                                         Declaration* frame_decl) {
    std::vector<NodePtr> rep;
    if (co.children.empty()) return rep;
    const int state_K = ++co_await_counter;
    // The operand's temporaries, constructed ahead of the protocol.
    std::vector<NodePtr> temporaries;
    auto after_temporaries = [&](std::vector<NodePtr> protocol) {
        protocol.insert(protocol.begin(), std::make_move_iterator(temporaries.begin()),
                        std::make_move_iterator(temporaries.end()));
        return protocol;
    };

    if (co.kind == NodeKind::CoYieldExpr) {
        // The awaiter is the `promise.yield_value(V)` prvalue.
        std::vector<NodePtr> args;
        args.push_back(std::move(co.children[0]));
        NodePtr yield_call = make_call(
            make_member_access(promise_ref(frame_decl, co),
                                "yield_value", co),
            std::move(args), co);
        // #2993 — [expr.yield]/1: `co_await promise.yield_value(V)`,
        // so a selected `operator co_await` makes the awaiter.
        if (yield_operator_operand) {
            NodePtr t = deep_copy(*yield_operator_operand);
            yield_call = apply_operator_co_await(st, std::move(yield_call), t, co);
        }
        keep_operand_temporaries(st, yield_call, frame_decl, temporaries, false);
        if (!yield_spill_field.empty()) {
            return after_temporaries(build_spilled_protocol(st, std::move(yield_call),
                                             frame_decl, state_K,
                                             yield_spill_field, co,
                                             kStoreSlotNumber,
                                             yield_suspend));
        }
        // `yield_value` overloads that return DIFFERENT awaiter types
        // (`promise_method_return_type` answers none): the awaiter of
        // THIS `co_yield` is the call's own result, typed as a
        // `co_await` operand is, in a fresh field of its own.
        if (coro_frame_body_for_spill && !yield_operator_operand) {
            NodePtr awaiter_type = infer_operand_type(*yield_call, st);
            if (awaiter_type && awaiter_type->kind != NodeKind::ReferenceType) {
                std::string_view fld = st.intern("__awaiter_" + std::to_string(state_K));
                if (add_awaiter_field(st, coro_frame_body_for_spill, awaiter_type.get(), fld,
                                      co)) {
                    declare_awaiter_member(st, fld);
                    const AwaitSuspend kind =
                        await_suspend_result(st, awaiter_type.get(), coro_user_body_scope);
                    return after_temporaries(
                        build_spilled_protocol(st, std::move(yield_call), frame_decl,
                                               state_K, fld, co, kStoreSlotNumber, kind));
                }
            }
        }
        return after_temporaries(build_suspend_protocol(st, std::move(yield_call),
                                         frame_decl, state_K, co,
                                         kStoreSlotNumber,
                                         yield_suspend));
    }
    if (co.kind != NodeKind::CoAwaitExpr) return rep;

    // [expr.await]/3 — the awaiter of an explicit `co_await E`.
    NodePtr operand = std::move(co.children[0]);
    // The type of the frame field the awaiter is spilled into, when
    // known: the awaiter's own type for a prvalue, a reference to it for
    // a glvalue.
    NodePtr awaiter_type;
    // /3.2 — `a` is `p.await_transform(E)` when the search for
    // `await_transform` in the promise class finds a declaration, and E
    // otherwise. (Not for `co_yield`, the initial and the final suspend.)
    if (is_await_transform_call(*operand)) {
        // Built and resolved already; only its object was not known.
        awaiter_type = infer_operand_type(*operand, st);
        operand->children[0]->children[0] = promise_ref(frame_decl, co);
    } else if (!class_functions(st, coro_promise_cls, "await_transform").empty()) {
        std::vector<NodePtr> args;
        args.push_back(std::move(operand));
        operand = make_call(
            make_member_access(promise_ref(frame_decl, co),
                                "await_transform", co),
            std::move(args), co);
        // A single non-template declaration's return type; a reference
        // return makes `a` a glvalue, and the field binds it.
        std::vector<const Declaration*> fns =
            class_functions(st, coro_promise_cls, "await_transform");
        if (fns.size() == 1 && !fns[0]->is_template) {
            if (const Node* rt = declared_awaiter_type(
                    value_category::decl_return_slot(*fns[0]))) {
                awaiter_type = deep_copy(*rt);
            }
        }
    }
    // /3.4 — `e` is the glvalue `o` itself, or the temporary a prvalue
    // `o` materializes. A glvalue awaiter (`Aw aw; co_await aw;`) is
    // therefore never copied: the frame keeps a reference to it, so the
    // state `await_suspend` leaves in it is what `await_resume` reads.
    if (!awaiter_type) {
        awaiter_type = infer_operand_type(*operand, st);
        if (awaiter_type && awaiter_type->kind != NodeKind::ReferenceType
            && value_category::is_lvalue_expr_shape(*operand)) {
            awaiter_type = make_lvalue_ref_type(*awaiter_type, co);
        }
    }
    // /3.3 — `o`: a selected `operator co_await` applied to `a`.
    operand = apply_operator_co_await(st, std::move(operand), awaiter_type, co);
    const AwaitSuspend kind =
        await_suspend_result(st, awaiter_type.get(), coro_user_body_scope);
    keep_operand_temporaries(st, operand, frame_decl, temporaries, false);

    // Spill the awaiter into a fresh `__awaiter_K` frame field and emit
    // the single-evaluation protocol. Falls back to the 3-eval protocol
    // when the awaiter's type is unknown (typical for receivers whose
    // member-call return type the current infer_type doesn't walk
    // through).
    if (coro_frame_body_for_spill && awaiter_type) {
        std::string fld_raw = "__awaiter_" + std::to_string(state_K);
        std::string_view fld = st.intern(fld_raw);
        if (add_awaiter_field(st, coro_frame_body_for_spill,
                                awaiter_type.get(), fld, co)) {
            declare_awaiter_member(st, fld);
            rep = build_spilled_protocol(st, std::move(operand),
                                            frame_decl, state_K, fld, co,
                                            kStoreSlotNumber, kind);
        }
    }
    if (rep.empty() && operand) {
        rep = build_suspend_protocol(st, std::move(operand), frame_decl,
                                        state_K, co, kStoreSlotNumber, kind);
    }
    return after_temporaries(std::move(rep));
}

// True when `n` holds a `co_await` / `co_yield` of THIS statement list.
// Nested function bodies and statement lists are skipped: their co_*
// nodes belong to another statement list and get rewritten when the walk
// reaches it.
bool has_suspend(const Node& n) {
    switch (n.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
        case NodeKind::Block:
            return false;
        case NodeKind::CoAwaitExpr:
        case NodeKind::CoYieldExpr:
            return true;
        default:
            break;
    }
    for (const NodePtr& c : n.children)
        if (c && has_suspend(*c)) return true;
    return false;
}

// Counter used by the flatten passes (and the conditional hoist below)
// — bumped each time a fresh label name is needed. Reset at the start of
// each `process_funcdef`.
int flatten_label_counter = 0;

// `__frame->F = (cond) ? true : false;` into a fresh `bool` frame member
// `F`, which the rest of the statement reads after the suspend points the
// branch below it may hold; null when the frame cannot take a member.
NodePtr store_branch_flag(SymbolTable& st, NodePtr cond, Declaration* frame_decl,
                          std::string_view fld, const Node& src) {
    auto bool_t = make_node(NodeKind::BuiltinType, src);
    bool_t->keyword_id = KeywordId::Bool;
    if (!add_awaiter_field(st, coro_frame_body_for_spill, bool_t.get(), fld, src))
        return nullptr;
    auto lit = [&](KeywordId v) {
        auto b = make_node(NodeKind::BoolLit, src);
        b->keyword_id = v;
        return b;
    };
    // The condition is contextually converted to `bool` ([expr.log.and]/1,
    // [expr.cond]/1): the operand of a `?:` condition, never a `bool`
    // copy-initialisation (an `explicit operator bool` would not take it).
    auto tern = make_node(NodeKind::TernaryExpr, src);
    tern->children.push_back(std::move(cond));
    tern->children.push_back(lit(KeywordId::True));
    tern->children.push_back(lit(KeywordId::False));
    auto assign = make_node(NodeKind::BinaryOp, src);
    assign->punct_id = PunctuatorId::Assign;
    assign->children.push_back(make_arrow_access(frame_ref(frame_decl, src), fld, src));
    assign->children.push_back(std::move(tern));
    return make_expr_stmt(std::move(assign), src);
}

// Defined with the reference-temporary split.
NodePtr awaited_type(SymbolTable& st, const Node& co, const Scope* at,
                     const Declaration** resume = nullptr);

// Each `co_await` in `e` becomes an lvalue of the type it yields; false when
// that type of one is not known.
bool replace_awaits_by_type(SymbolTable& st, NodePtr& e) {
    if (!e || !body_has_co(*e)) return true;
    if (e->kind == NodeKind::CoAwaitExpr) {
        NodePtr t = awaited_type(st, *e, coro_user_body_scope);
        if (!t) return false;
        const Node* bare = t.get();
        while (bare->kind == NodeKind::ReferenceType && !bare->children.empty())
            bare = bare->children[0].get();
        auto value = make_node(NodeKind::NamedCast, *e);
        value->text = st.intern("static_cast");
        value->keyword_id = KeywordId::StaticCast;
        value->children.push_back(make_lvalue_ref_type(*bare, *e));
        value->children.push_back(make_name_ref(st.intern("__cpplet_awaited"), *e));
        e = std::move(value);
        return true;
    }
    for (NodePtr& c : e->children)
        if (!replace_awaits_by_type(st, c)) return false;
    return true;
}

// The type of the condition `e` of a `switch`, when it is known before its
// suspensions are hoisted and is an integer or enumeration type; null
// otherwise (a class with a conversion function included).
const Node* switch_value_type(SymbolTable& st, const Node& e, NodePtr& holder) {
    NodePtr typed = deep_copy(e);
    if (!replace_awaits_by_type(st, typed)) return nullptr;
    holder = infer_operand_type(*typed, st);
    const Node* t = holder ? strip_ref_cv_alias(holder.get()) : nullptr;
    if (!t) return nullptr;
    if (t->kind == NodeKind::BuiltinType)
        return t->keyword_id == KeywordId::Auto || t->keyword_id == KeywordId::Void ? nullptr : t;
    if (names_enum(t)) return t;
    // A class is converted by its one conversion function
    // ([stmt.switch]/2), whose own type the value has.
    const Declaration* cls = class_named_by(st, t, coro_user_body_scope);
    const Scope* members = cls && cls->bases.empty() ? class_member_scope(st, cls) : nullptr;
    const Declaration* conversion = nullptr;
    if (members)
        for (const auto& kv : members->by_name) {
            if (kv.first.substr(0, 9) != "operator " || kv.first == "operator new"
                || kv.first == "operator new[]" || kv.first == "operator delete"
                || kv.first == "operator delete[]" || kv.first == "operator co_await")
                continue;
            if (conversion || kv.second.size() != 1) return nullptr;
            conversion = kv.second[0];
        }
    const Node* fn = conversion && !conversion->is_template ? conversion->ast_node : nullptr;
    if (!fn || fn->children.empty()) return nullptr;
    const Node* to = strip_ref_cv_alias(value_category::decl_return_slot(*conversion));
    if (!to) return nullptr;
    const bool integral = to->kind == NodeKind::BuiltinType && to->keyword_id != KeywordId::Auto
                          && to->keyword_id != KeywordId::Void;
    return integral || names_enum(to) ? to : nullptr;
}

// `__frame-><fld> = <cond>;`, the condition of a `switch` in a frame member
// of its type `type`.
NodePtr store_switch_value(SymbolTable& st, NodePtr cond, const Node& type,
                           Declaration* frame_decl, std::string_view fld, const Node& src) {
    if (!add_awaiter_field(st, coro_frame_body_for_spill, &type, fld, src)) return nullptr;
    auto assign = make_node(NodeKind::BinaryOp, src);
    assign->punct_id = PunctuatorId::Assign;
    assign->children.push_back(make_arrow_access(frame_ref(frame_decl, src), fld, src));
    assign->children.push_back(std::move(cond));
    return make_expr_stmt(std::move(assign), src);
}

// Hoist the suspend protocol of every `co_await` / `co_yield` in the
// expression at `slot` into `pre`, in evaluation order, and leave each
// one's `await_resume()` call where it was. A suspend point evaluated
// only CONDITIONALLY stays conditional (#3245): the right operand of a
// built-in `&&` / `||` ([expr.log.and]/1, [expr.log.or]/1) and the arms
// of a `?:` ([expr.cond]/1) hoist under a jump on the left operand /
// condition, whose value a `bool` frame member keeps for the statement:
//
//   __frame->__sc_K = (L) ? true : false;
//   if (__frame->__sc_K) {} else goto __sc_end_K;    // `||`: if (F) goto
//   <the protocols of R>
//   __sc_end_K: {}
//   … __frame->__sc_K && R' …                         // R' reads await_resume()
//
// and the operands a built-in comma sequences BEFORE a suspend point
// ([expr.comma]/1) are hoisted ahead of it as statements of their own
// (#3244), instead of running after the protocol in the statement left
// behind. An overloaded `&&` / `||` / `,` (a call: both operands are
// evaluated) is walked like any other expression.
void hoist_suspends(SymbolTable& st, NodePtr& slot, Declaration* frame_decl,
                    std::vector<NodePtr>& pre) {
    if (!slot || !has_suspend(*slot)) return;
    Node& n = *slot;
    const bool builtin = !n.resolved_decl;
    const bool logical = n.kind == NodeKind::BinaryOp && builtin && n.children.size() == 2
                         && (n.punct_id == PunctuatorId::LogicalAnd
                             || n.punct_id == PunctuatorId::LogicalOr)
                         && n.children[0] && n.children[1] && has_suspend(*n.children[1]);
    const bool conditional = n.kind == NodeKind::TernaryExpr && n.children.size() == 3
                             && n.children[0] && n.children[1] && n.children[2]
                             && (has_suspend(*n.children[1]) || has_suspend(*n.children[2]));
    if ((logical || conditional) && coro_frame_body_for_spill) {
        hoist_suspends(st, n.children[0], frame_decl, pre);
        keep_operand_temporaries(st, n.children[0], frame_decl, pre, false);
        const int k = ++flatten_label_counter;
        std::string_view fld = st.intern("__sc_" + std::to_string(k));
        std::string_view end_lbl = st.intern("__sc_end_" + std::to_string(k));
        NodePtr store = store_branch_flag(st, std::move(n.children[0]), frame_decl, fld, n);
        if (store) {
            pre.push_back(std::move(store));
            n.children[0] = make_arrow_access(frame_ref(frame_decl, n), fld, n);
            auto flag = [&] { return make_arrow_access(frame_ref(frame_decl, n), fld, n); };
            if (logical) {
                if (n.punct_id == PunctuatorId::LogicalAnd) {
                    pre.push_back(unless_cond(flag(), make_goto_stmt(end_lbl, n), n));
                } else {
                    auto if_goto = make_node(NodeKind::IfStmt, n);
                    if_goto->children.push_back(flag());
                    if_goto->children.push_back(make_goto_stmt(end_lbl, n));
                    pre.push_back(std::move(if_goto));
                }
                hoist_suspends(st, n.children[1], frame_decl, pre);
            } else {
                std::string_view else_lbl = st.intern("__sc_else_" + std::to_string(k));
                pre.push_back(unless_cond(flag(), make_goto_stmt(else_lbl, n), n));
                hoist_suspends(st, n.children[1], frame_decl, pre);
                pre.push_back(make_goto_stmt(end_lbl, n));
                pre.push_back(make_label_stmt(else_lbl, nullptr, n));
                hoist_suspends(st, n.children[2], frame_decl, pre);
            }
            pre.push_back(make_label_stmt(end_lbl, nullptr, n));
            return;
        }
        // No frame member: `n.children[0]` was not moved (the store is
        // built only once the member is in place).
    }
    if (n.kind == NodeKind::CommaExpr && builtin && n.children.size() >= 2) {
        std::size_t last = 0;
        for (std::size_t i = 0; i < n.children.size(); ++i)
            if (n.children[i] && has_suspend(*n.children[i])) last = i;
        if (last > 0) {
            for (std::size_t i = 0; i < last; ++i) {
                if (!n.children[i]) continue;
                hoist_suspends(st, n.children[i], frame_decl, pre);
                keep_operand_temporaries(st, n.children[i], frame_decl, pre, true);
                pre.push_back(make_expr_stmt(std::move(n.children[i]), n));
            }
            n.children.erase(n.children.begin(),
                             n.children.begin() + static_cast<std::ptrdiff_t>(last));
            if (n.children.size() == 1) {
                NodePtr only = std::move(n.children[0]);
                slot = std::move(only);   // `n` is gone from here on
            }
            hoist_suspends(st, slot, frame_decl, pre);
            return;
        }
    }
    if (n.kind == NodeKind::CoAwaitExpr || n.kind == NodeKind::CoYieldExpr) {
        // The innermost suspension of `co_await (co_await e)` runs first.
        for (NodePtr& ch : n.children) hoist_suspends(st, ch, frame_decl, pre);
        std::vector<NodePtr> rep = build_co_sequence(st, n, frame_decl);
        if (rep.empty()) return;
        NodePtr resume_stmt = std::move(rep.back());
        rep.pop_back();
        if (!resume_stmt || resume_stmt->kind != NodeKind::ExprStmt
            || resume_stmt->children.empty() || !resume_stmt->children[0])
            return;
        for (NodePtr& s : rep) pre.push_back(std::move(s));
        slot = std::move(resume_stmt->children[0]);
        return;
    }
    for (NodePtr& ch : n.children) hoist_suspends(st, ch, frame_decl, pre);
}

void rewrite_co_constructs(Node& node, Declaration* frame_decl,
                             std::string_view final_label,
                             SymbolTable& st) {
    // Don't descend into nested function/lambda bodies.
    switch (node.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
            return;
        default:
            break;
    }

    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (!node.children[i]) continue;
        Node& c = *node.children[i];

        // `co_yield V;` / `co_await E;` as a whole statement: the
        // protocol sequence REPLACES the statement (its trailing
        // `await_resume()` call is the statement's own value, discarded).
        // An operand that holds a suspend point of its own (`co_yield
        // co_await a;`, `co_yield c ? co_await a : 0;`) takes the
        // embedded hoist below instead, which hoists the inner one first:
        // here it was left in the `yield_value` / awaiter argument (a
        // Placeholder at run time).
        auto operand_suspends = [&](const Node& co) {
            for (const NodePtr& ch : co.children)
                if (ch && has_suspend(*ch)) return true;
            return false;
        };
        // The awaiters a statement constructs end after it, in reverse
        // order (`coro_awaiter_ends`), when the statement's end is the
        // end of their full-expression.
        std::vector<std::string_view> awaiter_ends;
        auto end_awaiters = [&](std::size_t at) {
            std::size_t n = 0;
            for (auto it = awaiter_ends.rbegin(); it != awaiter_ends.rend(); ++it, ++n)
                node.children.insert(node.children.begin() + static_cast<std::ptrdiff_t>(at + n),
                                     end_if_alive(st, frame_decl, *it, c));
            awaiter_ends.clear();
            return n;
        };
        if (c.kind == NodeKind::ExprStmt
            && !c.children.empty()
            && (c.children[0]->kind == NodeKind::CoYieldExpr
                 || c.children[0]->kind == NodeKind::CoAwaitExpr)
            && !(node.kind == NodeKind::Block && operand_suspends(*c.children[0]))) {
            if (node.kind == NodeKind::Block) coro_awaiter_ends = &awaiter_ends;
            std::vector<NodePtr> rep =
                build_co_sequence(st, *c.children[0], frame_decl);
            coro_awaiter_ends = nullptr;
            if (!rep.empty()) {
                node.children.erase(node.children.begin() + i);
                for (std::size_t j = 0; j < rep.size(); ++j) {
                    node.children.insert(node.children.begin() + i + j,
                                            std::move(rep[j]));
                }
                i += rep.size() - 1;
                i += end_awaiters(i + 1);
                continue;
            }
            awaiter_ends.clear();
        }

        // Embedded co_* — `int a = co_await e;`, `x = co_await e;`,
        // `f(co_await e);`, `co_return co_await e;`. Only the whole-
        // statement forms above used to be recognised; everywhere else
        // the co_* node survived into IR lowering as a Placeholder
        // (#391). Hoist the suspend protocol in front of the statement
        // and leave the awaited value — the protocol's trailing
        // `<awaiter>.await_resume()` call — where the co_* node was.
        // Restricted to statement lists: the hoisted statements need
        // sibling slots, and the resume label has to stay a sibling of
        // the dispatcher's `goto` (which only ever walks UP).
        //
        // The condition of an `if` / `switch` (`needs_flatten_for_co`),
        // the exit test of a flattened `while` / `for` / `do` included:
        // only its condition slot is searched — a branch holds no
        // suspend point here, or the statement would have been
        // flattened.
        const bool cond_only = (c.kind == NodeKind::IfStmt
                                || c.kind == NodeKind::SwitchStmt)
                               && !c.children.empty() && !header_decl(c);
        if (node.kind == NodeKind::Block
            && (c.kind == NodeKind::VarDecl
                 || c.kind == NodeKind::ExprStmt
                 || c.kind == NodeKind::ReturnStmt
                 || c.kind == NodeKind::CoReturnStmt
                 || cond_only)) {
            std::vector<NodePtr> pre;
            if (cond_only) {
                // An `if` condition (a flattened loop's exit test
                // included) is a full-expression: its awaiters end
                // before the branch, so the branch reads the condition
                // from a frame flag stored ahead of their ends. So is the
                // condition of a `switch`, stored as the value it is; one
                // whose type is not known here keeps its awaiters unended.
                NodePtr holder;
                const Node* switch_type =
                    c.kind == NodeKind::SwitchStmt && body_has_co(*c.children[0])
                        ? switch_value_type(st, *c.children[0], holder) : nullptr;
                if (c.kind == NodeKind::IfStmt || switch_type)
                    coro_awaiter_ends = &awaiter_ends;
                hoist_suspends(st, c.children[0], frame_decl, pre);
                coro_awaiter_ends = nullptr;
                if (!awaiter_ends.empty()) {
                    const int k = ++flatten_label_counter;
                    std::string_view fld = st.intern("__sc_" + std::to_string(k));
                    NodePtr store =
                        switch_type
                            ? store_switch_value(st, std::move(c.children[0]), *switch_type,
                                                 frame_decl, fld, c)
                            : store_branch_flag(st, std::move(c.children[0]), frame_decl, fld, c);
                    if (store) {
                        pre.push_back(std::move(store));
                        c.children[0] = make_arrow_access(frame_ref(frame_decl, c), fld, c);
                    }
                }
            } else {
                if (c.kind == NodeKind::VarDecl || c.kind == NodeKind::ExprStmt
                    || c.kind == NodeKind::CoReturnStmt)
                    coro_awaiter_ends = &awaiter_ends;
                for (NodePtr& ch : c.children) hoist_suspends(st, ch, frame_decl, pre);
                coro_awaiter_ends = nullptr;
            }
            if (!pre.empty()) {
                // `c` binds the Node, not the vector slot, so it stays
                // valid across the insert — only its index moves.
                for (std::size_t j = 0; j < pre.size(); ++j) {
                    node.children.insert(node.children.begin() + i + j,
                                            std::move(pre[j]));
                }
                i += pre.size();
            }
            if (cond_only) i += end_awaiters(i);
        }

        if (c.kind == NodeKind::CoReturnStmt) {
            NodePtr rep = rewrite_co_return(st, c, frame_decl, final_label);
            if (rep) {
                // The operand's awaiters end with its full-expression, the
                // `return_value` call — before the locals the jump ends.
                if (rep->kind == NodeKind::Block && !rep->children.empty()) {
                    std::size_t n = 0;
                    for (auto it = awaiter_ends.rbegin(); it != awaiter_ends.rend(); ++it, ++n)
                        rep->children.insert(
                            rep->children.begin() + static_cast<std::ptrdiff_t>(1 + n),
                            end_if_alive(st, frame_decl, *it, c));
                    awaiter_ends.clear();
                }
                node.children[i] = std::move(rep);
                continue;
            }
        }

        rewrite_co_constructs(c, frame_decl, final_label, st);
        i += end_awaiters(i + 1);
    }
}

// Convert
//   if (cond) { ... co_yield ... }                     // co_* in then
//   if (cond) { ... co_yield ... } else { ... }
// into the flat form
//   if (!cond) goto __endif_K;
//   <then-body children, spliced>
// __endif_K: {}
// (with else: insert `goto __endif_K; __else_K: {}; <else body>` before
//  the end label).
//
// After flattening, the suspend protocols inside the (former) branches
// live at the SAME block level as the dispatcher's gotos — the
// dispatcher can target their labels via cpplet's Goto walk-up.
//
// Returns the splice replacement; caller's walker erases the original
// IfStmt and inserts these in-place.
std::vector<NodePtr> flatten_if_with_co(SymbolTable& st, Node& ifs);

// Convert
//   while (cond) { ... co_yield ... }
// into
//   __while_top_K: {}
//   if (!cond) goto __while_end_K;
//   <body children, spliced>
//   goto __while_top_K;
// __while_end_K: {}
//
// `break` / `continue` inside the body are rewritten to
// `goto __while_end_K` / `goto __while_top_K` respectively (only
// for the OUTERMOST enclosing flattened loop; deeper original
// loops keep their natural cpplet `IrKind::Break` semantics until
// they themselves get flattened).
std::vector<NodePtr> flatten_while_with_co(SymbolTable& st, Node& ws);

// Convert
//   for (init; cond; step) { ... co_yield ... }
// into
//   init;
//   __for_top_K: {}
//   if (!cond) goto __for_end_K;
//   <body children, spliced>
//   __for_step_K: {}        // (continue target)
//   step;
//   goto __for_top_K;
//   __for_end_K: {}
//
// `break` → `goto __for_end_K`, `continue` → `goto __for_step_K`.
// The init clause's VarDecl is left in place — a follow-up
// `spill_locals` pass moves it to the heap frame so its value
// survives across suspends.
std::vector<NodePtr> flatten_for_with_co(SymbolTable& st, Node& fs);

// Convert
//   do { ... co_yield ... } while (cond);
// into
//   __do_top_K: {}
//   <body children, spliced>
//   __do_cont_K: {}         // (continue target — the cond test)
//   if (cond) goto __do_top_K;
//   __do_end_K: {}
//
// `break` → `goto __do_end_K`, `continue` → `goto __do_cont_K`
// (a `continue` in a do-while jumps to the condition, not to the
// top of the body).
std::vector<NodePtr> flatten_do_with_co(SymbolTable& st, Node& ds);

// Convert
//   switch (cond) { case A: X; break; default: Y; }
// into
//   switch (cond) {          // dispatch only — no user code left
//       case A:  goto __swcase_K_0;
//       default: goto __swcase_K_1;
//   }
//   goto __sw_end_K;         // no case matched and no `default:`
//   __swcase_K_0: {}
//   X;                       // `break` → `goto __sw_end_K`
//   __swcase_K_1: {}
//   Y;
//   __sw_end_K: {}
//
// Unlike the loop flatteners this one KEEPS a real SwitchStmt for the
// dispatch itself — the IR lowerer already turns it into a
// subject-temp + `if (subj == c) goto` chain (lower_stmt.cpp
// `lower_switch`), so replicating the case-comparison semantics
// (subject materialisation, integral promotion of the case constants)
// at AST level would only duplicate it. What matters for #573 is that
// the case BODIES move up to the enclosing statement list, where the
// resume dispatcher's walk-up goto can reach their suspend labels.
//
// Fallthrough survives for free: consecutive case bodies are emitted
// in source order with nothing but a label between them.
std::vector<NodePtr> flatten_switch_with_co(SymbolTable& st, Node& ss);

// Does an `if` / `switch` need its flattener? A suspend point in a
// branch / the body, or in a header declaration, does: the flattener
// splices them into the statement list. One in the plain CONDITION does
// not: the statement stays where it is, a statement of a list, and
// `rewrite_co_constructs` hoists the suspend protocol in front of it,
// as for `int a = co_await e;` ([stmt.if]/1, [stmt.switch]/1: the
// condition is evaluated before any branch). Flattening for it would
// also never end: the flattener's own exit test,
// `if (cond) {} else goto __endif_K`, carries the same condition and
// was flattened again, and again.
bool needs_flatten_for_co(const Node& s) {
    if (header_decl(s)) return body_has_co(s);
    for (std::size_t i = 1; i < s.children.size(); ++i)
        if (s.children[i] && body_has_co(*s.children[i])) return true;
    return false;
}

// Walk `node` recursively, replacing any IfStmt that contains a
// `co_*` construct in its then/else branches with the flat form.
// Stops at nested function-shaped boundaries.
void flatten_co_control_flow(SymbolTable& st, Node& node) {
    switch (node.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
            return;
        default:
            break;
    }
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (!node.children[i]) continue;
        Node& c = *node.children[i];
        // #2621 — a label is transparent: `lbl: S` is `lbl: ; S`. A
        // labelled statement carrying a suspend point is split into the
        // label (now on an empty block) and `S` behind it in this list,
        // where `S` is flattened like any other statement. Left labelled,
        // `S` — a loop, an `if`, a block, the protocol of a bare
        // `co_yield` — would be flattened one level BELOW the label, out
        // of reach of the resume dispatcher's walk-up `goto`. Only in a
        // statement list, for the positional-slot reason of the
        // bare-Block splice below; a labelled branch or loop body is
        // spliced into a list by its own flattener and met here then.
        if (node.kind == NodeKind::Block && c.kind == NodeKind::LabelStmt
            && c.children.size() >= 2 && c.children[1]
            && body_has_co(*c.children[1])) {
            NodePtr labelled = std::move(c.children[1]);
            c.children[1] = make_block(c);
            node.children.insert(node.children.begin()
                                     + static_cast<std::ptrdiff_t>(i) + 1,
                                 std::move(labelled));
            continue;   // the next iteration flattens `S`
        }
        // The statement flatteners below splice SEVERAL statements in
        // place of one, which only a statement list (`Block`) can take:
        // an `if`'s then / else slot or a loop's body is positional, and
        // an `else if` chain three deep put the innermost `if`'s pieces
        // into the middle `if`'s slots 3.., where nothing reads them —
        // the branch body was dropped and its `goto __endif_K` had no
        // label. A statement in such a slot is reached again once its
        // own flattener has spliced it into the enclosing list.
        const bool in_list = node.kind == NodeKind::Block;
        if (in_list && c.kind == NodeKind::IfStmt && needs_flatten_for_co(c)) {
            std::vector<NodePtr> rep = flatten_if_with_co(st, c);
            if (!rep.empty()) {
                node.children.erase(node.children.begin() + i);
                for (std::size_t j = 0; j < rep.size(); ++j) {
                    node.children.insert(node.children.begin() + i + j,
                                            std::move(rep[j]));
                }
                // Re-process the spliced statements — they may contain
                // their own nested if-with-co that need flattening too.
                --i;
                continue;
            }
        }
        if (in_list && c.kind == NodeKind::WhileStmt && body_has_co(c)) {
            std::vector<NodePtr> rep = flatten_while_with_co(st, c);
            if (!rep.empty()) {
                node.children.erase(node.children.begin() + i);
                for (std::size_t j = 0; j < rep.size(); ++j) {
                    node.children.insert(node.children.begin() + i + j,
                                            std::move(rep[j]));
                }
                --i;
                continue;
            }
        }
        if (in_list && c.kind == NodeKind::ForStmt && body_has_co(c)) {
            std::vector<NodePtr> rep = flatten_for_with_co(st, c);
            if (!rep.empty()) {
                node.children.erase(node.children.begin() + i);
                for (std::size_t j = 0; j < rep.size(); ++j) {
                    node.children.insert(node.children.begin() + i + j,
                                            std::move(rep[j]));
                }
                --i;
                continue;
            }
        }
        // #573 — a co_* directly inside a `case` (as opposed to inside
        // a switch that merely sits in a co-bearing loop body). Only
        // sound when the parent is a statement list, for the same
        // positional-slot reason as the bare-Block splice below.
        if (node.kind == NodeKind::Block && c.kind == NodeKind::SwitchStmt
            && needs_flatten_for_co(c)) {
            std::vector<NodePtr> rep = flatten_switch_with_co(st, c);
            if (!rep.empty()) {
                node.children.erase(node.children.begin() + i);
                for (std::size_t j = 0; j < rep.size(); ++j) {
                    node.children.insert(node.children.begin() + i + j,
                                            std::move(rep[j]));
                }
                --i;
                continue;
            }
        }
        if (in_list && c.kind == NodeKind::DoStmt && body_has_co(c)) {
            std::vector<NodePtr> rep = flatten_do_with_co(st, c);
            if (!rep.empty()) {
                node.children.erase(node.children.begin() + i);
                for (std::size_t j = 0; j < rep.size(); ++j) {
                    node.children.insert(node.children.begin() + i + j,
                                            std::move(rep[j]));
                }
                --i;
                continue;
            }
        }
        // A bare `{ ... co_yield ... }` block nests its suspend
        // labels one Block level below the dispatcher's gotos,
        // which only walk UP — splice the block's statements into
        // this statement list. Only sound when the parent IS a
        // statement list (`Block`): everywhere else a child slot is
        // positional (an IfStmt's second child is its then-branch,
        // a third one would read as the else-branch).
        if (node.kind == NodeKind::Block && c.kind == NodeKind::Block
            && body_has_co(c)) {
            std::vector<NodePtr> rep;
            for (NodePtr& bc : c.children) {
                if (bc) rep.push_back(std::move(bc));
            }
            node.children.erase(node.children.begin() + i);
            for (std::size_t j = 0; j < rep.size(); ++j) {
                node.children.insert(node.children.begin() + i + j,
                                        std::move(rep[j]));
            }
            // Re-process from the first spliced statement: it may
            // itself be a block / loop that still needs flattening.
            --i;
            continue;
        }
        flatten_co_control_flow(st, c);
    }
}

// Rewrite `break;` → `goto end_label;` and `continue;` →
// `goto continue_label;` inside `node`, stopping at nested
// loop/switch boundaries (where break/continue would target a
// different loop). `continue_label` typically aliases the loop's
// "top" (while) or "step" (for) so the right behaviour fires.
//
// The two statements have DIFFERENT boundaries (#389). A nested
// loop swallows both. A nested `switch` swallows only `break`
// ([stmt.break]/1 names "the nearest enclosing iteration statement
// or switch statement"); `continue` has no switch case at all
// ([stmt.cont]/1 — "the nearest enclosing iteration statement"), so
// a `continue` inside a switch inside this flattened loop still
// belongs to US and must become the loop's continue-goto. Returning
// at SwitchStmt for both left such a `continue` as a bare
// ContinueStmt in the flattened body, where it targets whatever the
// interpreter's innermost FLoop happens to be (in a resume function
// the coroutine's loop is gone — it IS the goto chain — so it hit
// the wrong loop or none at all).
//
// `end_label` empty means "break is not ours": the recursion is
// inside a nested switch, so a `break` there is left intact and the
// IR lowerer binds it to that switch's end (lower_stmt.cpp
// `break_ctx_`).
void rewrite_break_continue(Node& node, std::string_view continue_label,
                              std::string_view end_label, SymbolTable& st) {
    switch (node.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
        case NodeKind::WhileStmt:
        case NodeKind::ForStmt:
        case NodeKind::DoStmt:
            // A nested loop owns both its `break` and its `continue`.
            return;
        default:
            break;
    }
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (!node.children[i]) continue;
        Node& c = *node.children[i];
        if (c.kind == NodeKind::BreakStmt && !end_label.empty()) {
            node.children[i] = goto_ending_lifetimes(c, end_label);
            (void)st;
            continue;
        }
        if (c.kind == NodeKind::ContinueStmt) {
            node.children[i] = goto_ending_lifetimes(c, continue_label);
            continue;
        }
        if (c.kind == NodeKind::SwitchStmt) {
            // Descend with break-rewriting disabled: the switch keeps
            // its own `break`s, we still claim its `continue`s.
            rewrite_break_continue(c, continue_label, {}, st);
            continue;
        }
        rewrite_break_continue(c, continue_label, end_label, st);
    }
}

// A header / for-init declaration was registered by scope-builder in
// the statement's OWN scope; flattening lifts it into the enclosing
// statement list, so re-expose it in the enclosing scope for post-flatten
// lookup (lower_var_decl's `current_scope_->find_direct`).
void expose_in_enclosing_scope(SymbolTable& st, const Node& stmt,
                               const Node& vd) {
    Scope* own = st.scope_for(&stmt);
    // #2624 — each name of a structured binding.
    if (vd.kind == NodeKind::StructuredBindingDecl && own && own->parent
        && vd.children.size() >= 2 && vd.children[1]
        && vd.children[1]->kind == NodeKind::BracketGroup) {
        for (const NodePtr& c : vd.children[1]->children) {
            if (!c || c->kind != NodeKind::NameRef) continue;
            const auto* hits = own->find_direct(c->text);
            if (!hits) continue;
            auto& bucket = own->parent->by_name[c->text];
            for (Declaration* d : *hits)
                if (d && d->ast_node == &vd
                    && std::find(bucket.begin(), bucket.end(), d) == bucket.end())
                    bucket.push_back(d);
        }
        return;
    }
    if (vd.kind != NodeKind::VarDecl || vd.children.size() < 2
        || !vd.children[1] || vd.children[1]->kind != NodeKind::NameRef
        || !own || !own->parent)
        return;
    const std::string_view nm = vd.children[1]->text;
    auto* hits = own->find_direct(nm);
    if (!hits) return;
    auto& bucket = own->parent->by_name[nm];
    for (Declaration* d : *hits) {
        if (!d || d->ast_node != &vd) continue;
        bool already = false;
        for (Declaration* e : bucket) if (e == d) {
            already = true;
            break;
        }
        if (!already) bucket.push_back(d);
    }
}

// #2798 — a header declaration (`header_decl`) can be flattened when it
// is one plain VarDecl or a Block of them (a multi-declarator init): the
// declarations then sit in the flattened statement list, where
// `spill_locals` moves them into the frame like any other local, which
// a suspend point in the statement's body needs. Anything else (a
// structured binding, an `ExprStmt` init) — or, for a condition
// declaration, anything but one plain VarDecl — leaves the statement
// unflattened, as before.
bool header_is_flattenable(const Node& h) {
    auto plain = [](const Node& v) {
        return v.kind == NodeKind::VarDecl && v.children.size() >= 2
               && v.children[1] && v.children[1]->kind == NodeKind::NameRef;
    };
    if (plain(h)) return true;
    if (h.kind != NodeKind::Block || h.children.empty()) return false;
    // #2624 — a split structured binding (`split_structured_bindings`):
    // `{ E __sb_K = init; auto& [a, b] = __sb_K; }`.
    for (const NodePtr& c : h.children)
        if (!c || (!plain(*c) && c->kind != NodeKind::StructuredBindingDecl)) return false;
    return true;
}

// Lift the header declaration(s) into `out`.
void hoist_header_decl(SymbolTable& st, const Node& stmt, NodePtr hdr,
                       std::vector<NodePtr>& out) {
    if (hdr->kind == NodeKind::Block) {
        for (NodePtr& c : hdr->children) {
            expose_in_enclosing_scope(st, stmt, *c);
            out.push_back(std::move(c));
        }
        return;
    }
    expose_in_enclosing_scope(st, stmt, *hdr);
    out.push_back(std::move(hdr));
}

// The controlling value of a condition declaration ([stmt.pre]/4) — the
// declared variable — as a NameRef bound to its Declaration (the uses
// `rewrite_local_refs` routes through the frame), or null.
NodePtr condition_decl_ref(SymbolTable& st, const Node& stmt, Node& vd) {
    if (vd.kind != NodeKind::VarDecl || vd.children.size() < 2
        || !vd.children[1] || vd.children[1]->kind != NodeKind::NameRef)
        return nullptr;
    Declaration* d = find_decl_for_vardecl(st.scope_for(&stmt), &vd);
    if (!d) return nullptr;
    auto nr = make_name_ref(d->name, vd);
    nr->resolved_decl = d;
    return nr;
}

std::vector<NodePtr> flatten_while_with_co(SymbolTable& st, Node& ws) {
    std::vector<NodePtr> out;
    if (ws.children.size() < 2) return out;
    // #2798 — `while (T k = e)`: the condition is `k`, declared afresh
    // at the top of every iteration ([stmt.while]/2).
    NodePtr cond;
    const bool decl_cond = header_decl(ws) != nullptr;
    if (decl_cond) {
        if (ws.children[0]->kind != NodeKind::VarDecl) return out;
        cond = condition_decl_ref(st, ws, *ws.children[0]);
        if (!cond) return out;
    }
    int k = ++flatten_label_counter;
    std::string_view top_lbl = st.intern("__while_top_" + std::to_string(k));
    std::string_view end_lbl = st.intern("__while_end_" + std::to_string(k));

    // __while_top_K: {}
    out.push_back(make_label_stmt(top_lbl, nullptr, ws));
    if (decl_cond) hoist_header_decl(st, ws, std::move(ws.children[0]), out);
    else cond = std::move(ws.children[0]);

    // if (cond) {} else goto __while_end_K;  — a condition declaration's
    // variable dies on that exit too (`mark_local_lifetime_ends`).
    out.push_back(unless_cond(std::move(cond),
                              goto_ending_lifetimes(ws, end_lbl), ws));

    // Splice body children, rewriting break/continue to gotos.
    NodePtr body = std::move(ws.children[1]);
    if (body) {
        rewrite_break_continue(*body, top_lbl, end_lbl, st);
        if (body->kind == NodeKind::Block) {
            for (auto& bc : body->children) {
                if (bc) out.push_back(std::move(bc));
            }
        } else {
            out.push_back(std::move(body));
        }
    }

    // goto __while_top_K; __while_end_K: {}
    out.push_back(make_goto_stmt(top_lbl, ws));
    out.push_back(make_label_stmt(end_lbl, nullptr, ws));

    // Recurse for further nested control flow inside the splice.
    for (NodePtr& p : out) {
        if (p) flatten_co_control_flow(st, *p);
    }
    return out;
}

std::vector<NodePtr> flatten_do_with_co(SymbolTable& st, Node& ds) {
    // DoStmt children: (body, cond) — the parser already unwrapped
    // the `while (...)` ParenExpr into the bare condition.
    std::vector<NodePtr> out;
    if (ds.children.size() < 2) return out;
    int k = ++flatten_label_counter;
    std::string_view top_lbl  = st.intern("__do_top_"  + std::to_string(k));
    std::string_view cont_lbl = st.intern("__do_cont_" + std::to_string(k));
    std::string_view end_lbl  = st.intern("__do_end_"  + std::to_string(k));

    // __do_top_K: {}
    out.push_back(make_label_stmt(top_lbl, nullptr, ds));

    // Splice body children, rewriting break/continue to gotos.
    NodePtr body = std::move(ds.children[0]);
    if (body) {
        rewrite_break_continue(*body, cont_lbl, end_lbl, st);
        if (body->kind == NodeKind::Block) {
            for (auto& bc : body->children) {
                if (bc) out.push_back(std::move(bc));
            }
        } else {
            out.push_back(std::move(body));
        }
    }

    // __do_cont_K: {}; if (cond) goto __do_top_K; __do_end_K: {}
    // The condition runs AFTER the body, so unlike while/for the
    // test is not negated — it jumps back to the top.
    out.push_back(make_label_stmt(cont_lbl, nullptr, ds));
    NodePtr cond = std::move(ds.children[1]);
    if (cond && cond->kind == NodeKind::ExprStmt
        && !cond->children.empty()) {
        hoist_child(cond, 0);
    }
    if (cond && cond->kind != NodeKind::EmptyStmt) {
        auto if_goto = make_node(NodeKind::IfStmt, ds);
        if_goto->children.push_back(std::move(cond));
        if_goto->children.push_back(make_goto_stmt(top_lbl, ds));
        out.push_back(std::move(if_goto));
    }
    out.push_back(make_label_stmt(end_lbl, nullptr, ds));

    // Recurse for further nested control flow inside the splice.
    for (NodePtr& p : out) {
        if (p) flatten_co_control_flow(st, *p);
    }
    return out;
}

// Rewrite `break;` → `goto end_label;` for the breaks owned by ONE
// switch, i.e. stopping at every nested statement that swallows a
// break of its own ([stmt.break]/1: an iteration statement or another
// switch). `continue` is deliberately untouched: it never belongs to a
// switch, so either an enclosing flattened loop already claimed it
// (`rewrite_break_continue` descends through SwitchStmt for exactly
// that reason) or it still belongs to a real loop that is still there.
void rewrite_switch_break(Node& node, std::string_view end_label) {
    switch (node.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
        case NodeKind::WhileStmt:
        case NodeKind::ForStmt:
        case NodeKind::DoStmt:
        case NodeKind::SwitchStmt:
            return;
        default:
            break;
    }
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (!node.children[i]) continue;
        Node& c = *node.children[i];
        if (c.kind == NodeKind::BreakStmt) {
            node.children[i] = goto_ending_lifetimes(c, end_label);
            continue;
        }
        rewrite_switch_break(c, end_label);
    }
}

std::vector<NodePtr> flatten_switch_with_co(SymbolTable& st, Node& ss) {
    // SwitchStmt children: (cond, body-Block), or with a header
    // declaration (#2798) (init, cond, body-Block) / (decl, body-Block).
    std::vector<NodePtr> out;
    const Node* hdr = header_decl(ss);
    std::size_t body_i = 1;
    NodePtr cond;
    if (hdr) {
        if (!header_is_flattenable(*hdr)) return out;
        if (ss.children.size() >= 3 && ss.children[1]
            && rules::is_expr_kind(ss.children[1]->kind))
            body_i = 2;
        else if (hdr->kind != NodeKind::VarDecl)
            return out;
    }
    if (ss.children.size() <= body_i || !ss.children[body_i]
        || ss.children[body_i]->kind != NodeKind::Block) {
        return out;
    }
    if (hdr && body_i == 1) {
        cond = condition_decl_ref(st, ss, *ss.children[0]);
        if (!cond) return out;
    }
    if (hdr) hoist_header_decl(st, ss, std::move(ss.children[0]), out);
    if (!cond) cond = std::move(ss.children[body_i - 1]);
    Node& body = *ss.children[body_i];
    int k = ++flatten_label_counter;
    std::string_view end_lbl = st.intern("__sw_end_" + std::to_string(k));

    // The case bodies keep their `break`s only until here — rewrite
    // them against the hoisted end label before anything moves, so a
    // `break` nested inside an `if` in a case body is found too.
    rewrite_switch_break(body, end_lbl);

    // Pass 1 — name one label per case/default label, in source order.
    std::vector<std::string_view> labels(body.children.size());
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        const Node* c = body.children[i].get();
        if (!c) continue;
        if (c->kind == NodeKind::CaseLabel
            || c->kind == NodeKind::DefaultLabel) {
            labels[i] = st.intern("__swcase_" + std::to_string(k) + "_"
                                    + std::to_string(i));
        }
    }

    // Pass 2 — the dispatcher keeps the original cond and the original
    // case/default labels, but every body statement is replaced by a
    // single `goto` to the hoisted label.
    auto dispatch_body = make_block(body);
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        if (labels[i].empty()) continue;
        dispatch_body->children.push_back(std::move(body.children[i]));
        dispatch_body->children.push_back(
            make_goto_stmt(labels[i], *dispatch_body->children.back()));
    }
    auto dispatch = make_node(NodeKind::SwitchStmt, ss);
    dispatch->children.push_back(std::move(cond));
    dispatch->children.push_back(std::move(dispatch_body));
    out.push_back(std::move(dispatch));

    // Falling out of the dispatcher means "no case matched and there
    // is no default" — skip the whole body. Emitted unconditionally:
    // with a `default:` present the dispatcher always jumps and this
    // goto is simply dead.
    out.push_back(make_goto_stmt(end_lbl, ss));

    // Pass 3 — the body, hoisted flat. Statements ahead of the first
    // case label (legal, unreachable) land between the goto above and
    // the first hoisted label, so they stay unreachable.
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        if (!labels[i].empty()) {
            out.push_back(make_label_stmt(labels[i], nullptr, ss));
            continue;
        }
        if (body.children[i]) out.push_back(std::move(body.children[i]));
    }
    out.push_back(make_label_stmt(end_lbl, nullptr, ss));

    // Recurse for further nested control flow inside the splice.
    for (NodePtr& p : out) {
        if (p) flatten_co_control_flow(st, *p);
    }
    return out;
}

std::vector<NodePtr> flatten_for_with_co(SymbolTable& st, Node& fs) {
    // ForStmt children: (init, cond, step, body).
    std::vector<NodePtr> out;
    if (fs.children.size() < 4) return out;
    int k = ++flatten_label_counter;
    std::string_view top_lbl  = st.intern("__for_top_"  + std::to_string(k));
    std::string_view step_lbl = st.intern("__for_step_" + std::to_string(k));
    std::string_view end_lbl  = st.intern("__for_end_"  + std::to_string(k));

    // init; (typically a VarDecl). The variable's Declaration was
    // registered by scope-builder in the for-loop's OWN scope; we
    // re-expose it in the enclosing scope so post-flatten lookup
    // (lower_var_decl's `current_scope_->find_direct`) finds it.
    NodePtr init = std::move(fs.children[0]);
    if (init && init->kind != NodeKind::EmptyStmt) {
        expose_in_enclosing_scope(st, fs, *init);
        out.push_back(std::move(init));
    }

    // __for_top_K: {}
    out.push_back(make_label_stmt(top_lbl, nullptr, fs));

    // if (!cond) goto __for_end_K;
    // The ForStmt's cond child may arrive as a raw expression OR
    // wrapped in `ExprStmt` (parser variance); unwrap if needed.
    NodePtr cond = std::move(fs.children[1]);
    if (cond && cond->kind == NodeKind::ExprStmt
        && !cond->children.empty()) {
        hoist_child(cond, 0);
    }
    if (cond && cond->kind != NodeKind::EmptyStmt)
        out.push_back(unless_cond(std::move(cond), make_goto_stmt(end_lbl, fs), fs));

    // Body — splice children, rewriting break/continue to gotos.
    NodePtr body = std::move(fs.children[3]);
    if (body) {
        // continue → step label, break → end label.
        rewrite_break_continue(*body, step_lbl, end_lbl, st);
        if (body->kind == NodeKind::Block) {
            for (auto& bc : body->children) {
                if (bc) out.push_back(std::move(bc));
            }
        } else {
            out.push_back(std::move(body));
        }
    }

    // __for_step_K: {}; step; goto __for_top_K; __for_end_K: {}
    out.push_back(make_label_stmt(step_lbl, nullptr, fs));
    NodePtr step = std::move(fs.children[2]);
    if (step && step->kind == NodeKind::ExprStmt
        && !step->children.empty()) {
        hoist_child(step, 0);
    }
    if (step && step->kind != NodeKind::EmptyStmt) {
        out.push_back(make_expr_stmt(std::move(step), fs));
    }
    out.push_back(make_goto_stmt(top_lbl, fs));
    out.push_back(make_label_stmt(end_lbl, nullptr, fs));

    for (NodePtr& p : out) {
        if (p) flatten_co_control_flow(st, *p);
    }
    return out;
}

std::vector<NodePtr> flatten_if_with_co(SymbolTable& st, Node& ifs) {
    std::vector<NodePtr> out;
    if (ifs.children.size() < 2) return out;
    // #2798 — `if (init; cond)` / `if (T k = e)`: the header declaration
    // is lifted in front of the test (its lifetime end follows the
    // statement, `mark_local_lifetime_ends`), and slot 0 is then not the
    // condition — the same slot rule as lower_stmt.cpp `lower_if`.
    const Node* hdr = header_decl(ifs);
    std::size_t then_i = 1;
    NodePtr cond;
    if (hdr) {
        if (!header_is_flattenable(*hdr)) return out;
        if (ifs.children.size() >= 3 && ifs.children[1]
            && rules::is_expr_kind(ifs.children[1]->kind)) {
            then_i = 2;
        } else {
            if (hdr->kind != NodeKind::VarDecl) return out;
            cond = condition_decl_ref(st, ifs, *ifs.children[0]);
            if (!cond) return out;
        }
    }
    if (ifs.children.size() <= then_i) return out;
    if (hdr) hoist_header_decl(st, ifs, std::move(ifs.children[0]), out);
    if (!cond) cond = std::move(ifs.children[then_i - 1]);
    int k = ++flatten_label_counter;
    std::string_view endif_lbl = st.intern("__endif_" + std::to_string(k));
    std::string_view else_lbl  = st.intern("__else_"  + std::to_string(k));
    bool has_else = ifs.children.size() > then_i + 1 && ifs.children[then_i + 1];

    // Synthesise `if (cond) {} else goto __endif_K;` (or `__else_K`).
    out.push_back(unless_cond(std::move(cond),
                              make_goto_stmt(has_else ? else_lbl : endif_lbl, ifs),
                              ifs));

    // Splice the then-branch's children at this level. If the branch
    // is a Block, unwrap; if it's a single stmt, append.
    auto splice_branch = [&](NodePtr branch) {
        if (!branch) return;
        if (branch->kind == NodeKind::Block) {
            for (auto& bc : branch->children) {
                if (bc) out.push_back(std::move(bc));
            }
        } else {
            out.push_back(std::move(branch));
        }
    };
    splice_branch(std::move(ifs.children[then_i]));

    if (has_else) {
        // goto __endif_K (so the then-fallthrough doesn't run the else)
        out.push_back(make_goto_stmt(endif_lbl, ifs));
        out.push_back(make_label_stmt(else_lbl, nullptr, ifs));
        splice_branch(std::move(ifs.children[then_i + 1]));
    }
    out.push_back(make_label_stmt(endif_lbl, nullptr, ifs));

    // The freshly-emitted children may themselves contain further
    // co-bearing if-stmts (nested `if (a) if (b) co_yield;` etc).
    // The caller's walker re-processes the splice region — but the
    // emitted statements may not all be direct children of a Block,
    // so we also recurse here on each piece to flatten in-place.
    for (NodePtr& p : out) {
        if (p) flatten_co_control_flow(st, *p);
    }
    return out;
}

// Tier 4 — generic local spilling. Records for each spilled
// VarDecl which Declaration the body's NameRefs are pointing at
// and which heap-frame field they should redirect to.
// The declarations of the locals usable in constant expressions
// (`SpilledLocal::constant`), as they were written: what evaluates one
// follows the name to its initializer.
std::vector<NodePtr> constant_local_decls;

// The declaration in the statement `s` of a local that lives in the frame,
// or null: `T x …;`, or `constexpr T x …;` with its specifiers.
NodePtr* frame_local_decl(NodePtr& s) {
    if (!s) return nullptr;
    if (s->kind == NodeKind::VarDecl) return &s;
    if (s->kind != NodeKind::DeclModifierList || s->children.size() < 2 || !s->children.back()
        || s->children.back()->kind != NodeKind::VarDecl)
        return nullptr;
    for (std::size_t i = 0; i + 1 < s->children.size(); ++i)
        if (!s->children[i]
            || (s->children[i]->kind != NodeKind::AttributeList
                && s->children[i]->keyword_id != KeywordId::Constexpr))
            return nullptr;
    return &s->children.back();
}

// `[[maybe_unused]] T x …;` is `T x …;` to every walk below.
void drop_local_attributes(Node& n) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    for (NodePtr& c : n.children) {
        if (!c) continue;
        if (n.kind == NodeKind::Block && c->kind == NodeKind::DeclModifierList
            && c->children.size() >= 2 && c->children.back()
            && c->children.back()->kind == NodeKind::VarDecl
            && std::all_of(c->children.begin(), c->children.end() - 1, [](const NodePtr& m) {
                   return m && m->kind == NodeKind::AttributeList;
               })) {
            NodePtr vd = std::move(c->children.back());
            c = std::move(vd);
        }
        drop_local_attributes(*c);
    }
}

// May the local `d`, declared by `vd`, be named in a constant expression
// ([expr.const]/4): a `constexpr` one, or a `const` one of integer type with
// an initializer?
bool is_constant_local(const Declaration& d, const Node& vd) {
    if (vd.children.size() < 3 || !vd.children[0] || !vd.children[2] || body_has_co(vd))
        return false;
    if (d.is_constexpr) return true;
    const Node& t = *vd.children[0];
    return t.kind == NodeKind::QualifiedType && t.keyword_id == KeywordId::Const
           && t.children.size() == 1 && t.children[0]
           && t.children[0]->kind == NodeKind::BuiltinType
           && t.children[0]->keyword_id != KeywordId::Auto;
}

// Is `t` the type of a local whose value a cast of its initializer has?
bool is_scalar_constant_type(const Node* t) {
    t = strip_cv_alias(t);
    return t && ((t->kind == NodeKind::BuiltinType && t->keyword_id != KeywordId::Auto)
                 || t->kind == NodeKind::PointerType || names_enum(t));
}

// Is child `i` of `n` a constant expression by its place: a `static_assert`,
// a template argument, an array bound, a `case`, an `if constexpr`, a part of
// a requires-expression, or in a local enumeration or class, which can name a
// local in no other way?
bool is_constant_expression_place(const Node& n, std::size_t i) {
    switch (n.kind) {
        case NodeKind::StaticAssertDecl: case NodeKind::TemplateArgList:
        case NodeKind::EnumDecl: case NodeKind::ClassDecl: case NodeKind::RequiresExpr:
            return true;
        case NodeKind::ArrayType:
            return i == 1;
        case NodeKind::CaseLabel:
            return i == 0;
        case NodeKind::IfStmt:
            return i == 0 && n.keyword_id == KeywordId::Constexpr;
        default:
            return false;
    }
}

bool is_capturing_lambda(const Node& n) {
    if (n.kind != NodeKind::LambdaExpr || n.children.empty() || !n.children[0]) return false;
    const Node& list = *n.children[0];
    return list.kind == NodeKind::CaptureList
           && (!list.children.empty() || list.punct_id == PunctuatorId::Assign
               || list.punct_id == PunctuatorId::Amp);
}

bool holds_capturing_lambda(const Node& n) {
    return is_capturing_lambda(n)
           || std::any_of(n.children.begin(), n.children.end(),
                          [](const NodePtr& c) { return c && holds_capturing_lambda(*c); });
}

// The initializer of `static const T x = …;` or of a `constexpr` one.
NodePtr* constant_declaration_init(Node& s, bool& is_static) {
    if (s.kind != NodeKind::DeclModifierList || s.children.empty() || !s.children.back()
        || s.children.back()->kind != NodeKind::VarDecl
        || s.children.back()->children.size() < 3 || !s.children.back()->children[2])
        return nullptr;
    is_static = false;
    bool is_constexpr = false;
    for (const NodePtr& m : s.children) {
        if (!m || m->kind != NodeKind::TokenKw) continue;
        is_static = is_static || m->keyword_id == KeywordId::Static;
        is_constexpr = is_constexpr || m->keyword_id == KeywordId::Constexpr;
    }
    const Node* t = s.children.back()->children[0].get();
    const bool is_const = t && t->kind == NodeKind::QualifiedType
                          && t->keyword_id == KeywordId::Const;
    return is_constexpr || (is_static && is_const) ? &s.children.back()->children[2] : nullptr;
}

bool is_immediate_call(const Node& n) {
    return n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
           && n.children[0]->resolved_decl && n.children[0]->resolved_decl->is_consteval;
}

// The constants that stay locals of the resume function. A constant
// expression that is evaluated there names them, and can neither read the
// frame nor follow the name to a declaration outside the function:
// - a class or array constant named in a `static constexpr`, a `constexpr`
//   of an `if` header, an argument of a `consteval` function, a `case` or a
//   requires-expression;
// - a `constexpr` whose initializer has a lambda with captures, and every
//   `constexpr` named in it: a capture needs the enclosing variable.
std::vector<const Declaration*> constants_kept_local;

void keep_constant_local(const Declaration* d) {
    if (std::find(constants_kept_local.begin(), constants_kept_local.end(), d)
        == constants_kept_local.end())
        constants_kept_local.push_back(d);
}

// Keep the constants that `e` names, through their initializers: the class
// and array ones, or with `captured` every `constexpr`. `seen` ends a
// declaration that names itself.
void keep_constants_named_in(const Node& e, bool captured,
                             std::vector<const Declaration*>& seen) {
    if (const Declaration* d = e.kind == NodeKind::NameRef ? e.resolved_decl : nullptr;
        d && d->ast_node && d->ast_node->kind == NodeKind::VarDecl
        && is_constant_local(*d, *d->ast_node)
        && std::find(seen.begin(), seen.end(), d) == seen.end()) {
        seen.push_back(d);
        if (captured ? d->is_constexpr
                     : !is_scalar_constant_type(d->ast_node->children[0].get()))
            keep_constant_local(d);
        keep_constants_named_in(*d->ast_node->children[2], captured, seen);
    }
    for (const NodePtr& c : e.children)
        if (c) keep_constants_named_in(*c, captured, seen);
}

void keep_constants_named_in(const Node& e, bool captured) {
    std::vector<const Declaration*> seen;
    keep_constants_named_in(e, captured, seen);
}

// `constant`: `n` is in a constant expression.
void collect_constants_kept_local(Scope* search_root, Node& n, bool in_block, bool constant) {
    bool is_static = false;
    if (const NodePtr* init = constant_declaration_init(n, is_static)) {
        if (is_static || !in_block) keep_constants_named_in(**init, false);
        if (holds_capturing_lambda(**init)) {
            if (const Declaration* d = find_decl_for_vardecl(search_root, n.children.back().get()))
                keep_constant_local(d);
            constant = true;
        }
    }
    if (is_immediate_call(n)) {
        keep_constants_named_in(n, false);
        constant = true;
    }
    if (n.kind == NodeKind::CaseLabel && !n.children.empty() && n.children[0])
        keep_constants_named_in(*n.children[0], false);
    if (n.kind == NodeKind::RequiresExpr) keep_constants_named_in(n, false);
    if (constant && is_capturing_lambda(n)) keep_constants_named_in(n, true);
    for (std::size_t i = 0; i < n.children.size(); ++i)
        if (n.children[i])
            collect_constants_kept_local(search_root, *n.children[i], n.kind == NodeKind::Block,
                                         constant || is_constant_expression_place(n, i));
}

struct SpilledLocal {
    Declaration* decl;
    std::string_view field_name;
    bool constant = false;
};

// Find a Declaration whose `ast_node` is the given VarDecl by
// walking `root` and its descendants. Used to recover the
// scope-builder's Declaration for a body VarDecl when the
// flatten pass has moved it out of its original scope.
Declaration* find_decl_for_vardecl(Scope* root, Node* vd) {
    if (!root || !vd) return nullptr;
    std::vector<Scope*> stack = {root};
    while (!stack.empty()) {
        Scope* s = stack.back();
        stack.pop_back();
        for (Scope* c : s->children) stack.push_back(c);
        for (auto& kv : s->by_name) {
            for (Declaration* d : kv.second) {
                if (d && d->ast_node == vd) return d;
            }
        }
    }
    return nullptr;
}

// #2624 — the Declarations of a structured binding's names: scope-builder
// registers one per name, each with the StructuredBindingDecl as its
// `ast_node` (`register_structured_binding`), in bracket order.
std::vector<Declaration*> binding_decls(Scope* root, const Node& sbd) {
    std::vector<Declaration*> out;
    if (sbd.children.size() < 3 || !sbd.children[1]
        || sbd.children[1]->kind != NodeKind::BracketGroup)
        return out;
    Declaration* any = find_decl_for_vardecl(root, const_cast<Node*>(&sbd));
    if (!any || !any->owning_scope) return out;
    for (const NodePtr& c : sbd.children[1]->children) {
        if (!c || c->kind != NodeKind::NameRef) continue;
        Declaration* hit = nullptr;
        if (const auto* ds = any->owning_scope->find_direct(c->text))
            for (Declaration* d : *ds)
                if (d && d->ast_node == &sbd) { hit = d; break; }
        if (!hit) return {};
        out.push_back(hit);
    }
    return out;
}

// Defined with `split_reference_temporary`.
NodePtr awaited_type(SymbolTable& st, const Node& co, const Scope* at,
                     const Declaration** resume);
NodePtr awaited_prvalue_type(SymbolTable& st, const Node& init, const Scope* at);

// The type of an initializer at the split: `infer_operand_type`, else —
// for a name of a variable, which `infer_type` looks up from the function
// scope and so misses in a nested block — the variable's declared type.
NodePtr operand_or_declared_type(const Node& e, SymbolTable& st) {
    if (NodePtr t = infer_operand_type(e, st)) return t;
    if (e.kind != NodeKind::NameRef || !e.resolved_decl) return nullptr;
    const Declaration* d = e.resolved_decl;
    if (d->kind != DeclKind::Variable) return nullptr;
    if (d->synthesized_type) return deep_copy(*d->synthesized_type);
    const Node* a = d->ast_node;
    if (a && (a->kind == NodeKind::VarDecl || a->kind == NodeKind::ParamDecl)
        && !a->children.empty() && a->children[0])
        return deep_copy(*a->children[0]);
    return nullptr;
}

// #2624 — the number of scalar copies spelling an array type `t`
// element-wise takes (`int[2][3]` → 6), or 0 when it cannot be spelled:
// a bound that is no literal, or an innermost element that is not
// provably a non-array — a scalar, a pointer, or a name pinned to a class
// or an enumeration (an alias might name an array, which an initializer
// list cannot copy).
std::int64_t array_copy_leaves(const Node* t) {
    if (!t || t->kind != NodeKind::ArrayType || t->children.size() != 2 || !t->children[0]
        || !t->children[1] || t->children[1]->kind != NodeKind::IntegerLit
        || t->children[1]->int_value <= 0 || t->children[1]->int_value > 64)
        return 0;
    const std::int64_t n = t->children[1]->int_value;
    const Node* el = t->children[0].get();
    while (el && el->kind == NodeKind::QualifiedType && !el->children.empty())
        el = el->children[0].get();
    if (!el) return 0;
    if (el->kind == NodeKind::ArrayType) {
        const std::int64_t inner = array_copy_leaves(el);
        return inner > 0 && inner <= 64 ? n * inner : 0;
    }
    const Declaration* ed = el->resolved_decl;
    if (!ed && el->kind == NodeKind::QualifiedName && !el->children.empty()
        && el->children.back())
        ed = el->children.back()->resolved_decl;
    const bool plain =
        (el->kind == NodeKind::BuiltinType && el->keyword_id != KeywordId::Auto)
        || el->kind == NodeKind::PointerType
        || ((el->kind == NodeKind::NameRef || el->kind == NodeKind::QualifiedName)
            && ed && ed->kind == DeclKind::Type && ed->ast_node
            && (ed->ast_node->kind == NodeKind::ClassDecl
                || ed->ast_node->kind == NodeKind::EnumDecl));
    return plain ? n : 0;
}

// `{src[0], …, src[N-1]}` for an array type `t` that `array_copy_leaves`
// accepts — nested for an array element (`{{m[0][0], m[0][1]}, …}`).
NodePtr array_copy_list(const Node& t, const Node& src, const Node& loc) {
    auto list = make_node(NodeKind::InitList, loc);
    const Node* el = t.children[0].get();
    while (el->kind == NodeKind::QualifiedType && !el->children.empty())
        el = el->children[0].get();
    for (std::int64_t i = 0; i < t.children[1]->int_value; ++i) {
        auto sub = make_node(NodeKind::SubscriptExpr, loc);
        sub->children.push_back(deep_copy(src));
        sub->children.push_back(make_state_value(static_cast<int>(i), loc));
        if (el->kind == NodeKind::ArrayType)
            list->children.push_back(array_copy_list(*el, *sub, loc));
        else
            list->children.push_back(std::move(sub));
    }
    return list;
}

// #2624 — a structured binding whose hidden variable `e` is an OBJECT
// (`auto [a, b] = init;`, [dcl.struct.bind]/1: `e` is declared as if by
// `auto e = init;`) becomes, before flattening,
//   `E __sb_K = init;  auto& [a, b] = __sb_K;`
// with `E` the declared type of `e`: the hidden object is then an
// ordinary local — spilled into the frame, its lifetime ended where the
// declaration's scope ends, destroyed by `destroy()` / an exception — and
// the declaration left behind is the reference form, whose names
// `spill_locals` gives frame members. A CLASS `e` is split, and an
// ARRAY `e` initialised from a name (its copy spelled element-wise,
// below); anything else is left as it was.
bool is_prvalue_init(const Node& e);

NodePtr split_structured_binding(SymbolTable& st, Node& sbd, Scope* func_scope,
                                 int& counter) {
    if (sbd.kind != NodeKind::StructuredBindingDecl || sbd.children.size() < 3
        || !sbd.children[0] || !sbd.children[2])
        return nullptr;
    // #2490 — the REFERENCE form bound to a prvalue (`const auto& [a, b] =
    // mk();`, `auto&& [a, b] = mk();`): `e` is a reference bound to a
    // temporary whose lifetime is its own ([class.temporary]/6), across
    // every suspend point in its scope. The temporary becomes an ordinary
    // local, `E __sb_K = init;`, and the declaration binds it by name —
    // the same members, an lvalue `e` either way.
    if (sbd.children[0]->kind == NodeKind::ReferenceType) {
        const Node* spec = sbd.children[0]->children.empty()
            ? nullptr : sbd.children[0]->children[0].get();
        while (spec && spec->kind == NodeKind::QualifiedType && !spec->children.empty())
            spec = spec->children[0].get();
        if (!spec || spec->kind != NodeKind::BuiltinType
            || spec->keyword_id != KeywordId::Auto)
            return nullptr;
        const std::vector<Declaration*> names = binding_decls(func_scope, sbd);
        if (names.empty() || !names[0]->owning_scope) return nullptr;
        // A `co_await`'s names have no types yet (nothing could type their
        // initializer): they take them from the temporary, or from the
        // reference local a glvalue (`P& await_resume()`) is bound to.
        NodePtr t = awaited_type(st, *sbd.children[2], names[0]->owning_scope);
        const bool awaited = t != nullptr;
        bool glvalue = false;
        if (awaited) {
            const Node* r = t.get();
            for (int hop = 0; r && r->kind != NodeKind::ReferenceType && hop < 8; ++hop)
                r = value_category::alias_hop_through_pin(r);
            glvalue = r && r->kind == NodeKind::ReferenceType;
            if (glvalue) t = deep_copy(*r);
            else if (value_category::return_type_category(t.get())
                     != value_category::OpCallCategory::PRValue)
                return nullptr;
        } else {
            if (!is_prvalue_init(*sbd.children[2])) return nullptr;
            t = operand_or_declared_type(*sbd.children[2], st);
        }
        while (!glvalue && t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) {
            NodePtr inner = std::move(t->children[0]);
            t = std::move(inner);
        }
        if (!t || (!glvalue && t->kind != NodeKind::NameRef && t->kind != NodeKind::TemplateId
                   && t->kind != NodeKind::QualifiedName))
            return nullptr;
        std::string_view name = st.intern("__sb_" + std::to_string(counter++));
        NodePtr vd = make_var_decl(std::move(t), name, std::move(sbd.children[2]), sbd);
        Declaration* e_decl = st.make_declaration(name, DeclKind::Variable,
                                                  names[0]->owning_scope, vd.get());
        e_decl->location = sbd.start_loc;
        auto use = make_name_ref(name, sbd);
        use->resolved_decl = e_decl;
        sbd.children[2] = std::move(use);
        if (awaited)
            type_structured_binding_names(sbd, st, names[0]->owning_scope,
                                          st.instance_registry());
        return vd;
    }
    // `auto` / `const auto` / `volatile auto` …: the qualifiers of `e`.
    const Node* spec = sbd.children[0].get();
    while (spec && spec->kind == NodeKind::QualifiedType && !spec->children.empty())
        spec = spec->children[0].get();
    if (!spec || spec->kind != NodeKind::BuiltinType || spec->keyword_id != KeywordId::Auto)
        return nullptr;
    const Node& init = *sbd.children[2];
    NodePtr t = operand_or_declared_type(init, st);
    // `auto [a, b] = co_await e;`: `e` is initialized from the value of the
    // `co_await`, whose type the walk above cannot read.
    bool awaited = false;
    if (!t) {
        const std::vector<Declaration*> names = binding_decls(func_scope, sbd);
        t = awaited_type(st, init, names.empty() ? func_scope : names[0]->owning_scope);
        awaited = t != nullptr;
    }
    // A built-in `*p` / `a[i]` (a range-for's `*__begin` over an array):
    // the element type of the pointer / array operand.
    if (!t && !init.children.empty() && init.children[0]
        && ((init.kind == NodeKind::UnaryOp && init.punct_id == PunctuatorId::Star
             && init.children.size() == 1)
            || init.kind == NodeKind::SubscriptExpr)) {
        NodePtr bt = operand_or_declared_type(*init.children[0], st);
        while (bt && (bt->kind == NodeKind::ReferenceType
                      || bt->kind == NodeKind::QualifiedType)
               && !bt->children.empty()) {
            NodePtr inner = std::move(bt->children[0]);
            bt = std::move(inner);
        }
        if (bt && (bt->kind == NodeKind::PointerType || bt->kind == NodeKind::ArrayType)
            && !bt->children.empty() && bt->children[0])
            t = std::move(bt->children[0]);
    }
    while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
           && !t->children.empty()) {
        NodePtr inner = std::move(t->children[0]);
        t = std::move(inner);
    }
    // An ARRAY `e` ([dcl.struct.bind]/1: "each element is copy-initialized
    // ... from the corresponding element of the assignment-expression")
    // is split only when the initializer is a NAME, so that spelling the
    // copy element-wise — `T __sb_K[N] = {init[0], …, init[N-1]};`, nested
    // for an array of arrays — evaluates nothing twice, and only when
    // `array_copy_leaves` can spell it.
    bool array_e = false;
    if (t && t->kind == NodeKind::ArrayType) {
        const std::int64_t leaves = array_copy_leaves(t.get());
        if (init.kind != NodeKind::NameRef || !init.resolved_decl || leaves <= 0
            || leaves > 64)
            return nullptr;
        array_e = true;
    }
    else if (!t || (t->kind != NodeKind::NameRef && t->kind != NodeKind::TemplateId
                    && t->kind != NodeKind::QualifiedName))
        return nullptr;
    const std::vector<Declaration*> names = binding_decls(func_scope, sbd);
    if (names.empty() || !names[0]->owning_scope) return nullptr;
    // E: `t` under the declaration's own cv (an array's on its element).
    NodePtr e_type = std::move(t);
    NodePtr array_init = array_e ? array_copy_list(*e_type, init, init) : nullptr;
    // (an array's on its innermost element)
    NodePtr* cv_slot = &e_type;
    while (array_e && (*cv_slot)->kind == NodeKind::ArrayType)
        cv_slot = &(*cv_slot)->children[0];
    std::vector<KeywordId> cv;
    for (const Node* q = sbd.children[0].get();
         q && q->kind == NodeKind::QualifiedType && !q->children.empty();
         q = q->children[0].get())
        cv.push_back(q->keyword_id);
    for (auto it = cv.rbegin(); it != cv.rend(); ++it) {
        auto q = make_node(NodeKind::QualifiedType, sbd);
        q->keyword_id = *it;
        q->children.push_back(std::move(*cv_slot));
        *cv_slot = std::move(q);
    }
    if (array_e) sbd.children[2] = std::move(array_init);
    std::string_view name = st.intern("__sb_" + std::to_string(counter++));
    NodePtr vd = make_var_decl(std::move(e_type), name, std::move(sbd.children[2]), sbd);
    Declaration* e_decl = st.make_declaration(name, DeclKind::Variable,
                                              names[0]->owning_scope, vd.get());
    e_decl->location = sbd.start_loc;
    auto ref = make_node(NodeKind::ReferenceType, *sbd.children[0]);
    ref->punct_id = PunctuatorId::Amp;
    auto aut = make_node(NodeKind::BuiltinType, *sbd.children[0]);
    aut->keyword_id = KeywordId::Auto;
    ref->children.push_back(std::move(aut));
    sbd.children[0] = std::move(ref);
    auto use = make_name_ref(name, sbd);
    use->resolved_decl = e_decl;
    sbd.children[2] = std::move(use);
    if (awaited)
        type_structured_binding_names(sbd, st, names[0]->owning_scope, st.instance_registry());
    return vd;
}

// An enumerator's name (`A`, `E::B`) — a prvalue ([expr.prim.id.unqual]/3).
bool is_enumerator_name(const Node& e) {
    const Declaration* d = e.resolved_decl;
    if (!d && e.kind == NodeKind::QualifiedName && !e.children.empty() && e.children.back())
        d = e.children.back()->resolved_decl;
    return d && d->kind == DeclKind::Enumerator;
}

// A type node that names an enumeration.
bool names_enum(const Node* t) {
    const Declaration* d = t ? t->resolved_decl : nullptr;
    if (!d && t && t->kind == NodeKind::QualifiedName && !t->children.empty()
        && t->children.back())
        d = t->children.back()->resolved_decl;
    return d && d->kind == DeclKind::Type && d->ast_node
           && d->ast_node->kind == NodeKind::EnumDecl;
}

// #2490 — is `e` provably a PRVALUE (so a reference bound to it binds a
// materialised temporary, [dcl.init.ref]/5.3)? A non-string literal, a
// call of a function whose declared return type is PROVABLY no reference
// (`value_category::return_type_category`; an unfollowed alias is not), an
// explicit type conversion in functional notation (`S(6)`, `A{1, 2}`: the
// call pinned at the class), a built-in arithmetic / comparison / logical
// operator ([expr.arith.conv] et seq. yield prvalues), a conditional whose
// arms both are. Anything else answers false.
bool is_prvalue_init(const Node& e) {
    switch (e.kind) {
        case NodeKind::IntegerLit: case NodeKind::FloatLit: case NodeKind::CharLit:
        case NodeKind::BoolLit: case NodeKind::NullPtrLit:
            return e.ud_suffix.empty();
        case NodeKind::ParenExpr:
            return e.children.size() == 1 && e.children[0] && is_prvalue_init(*e.children[0]);
        case NodeKind::TernaryExpr:
            return e.children.size() == 3 && e.children[1] && e.children[2]
                   && is_prvalue_init(*e.children[1]) && is_prvalue_init(*e.children[2]);
        case NodeKind::BinaryOp:
            if (e.resolved_decl) break;   // a user operator: its return type says
            switch (e.punct_id) {
                case PunctuatorId::Plus: case PunctuatorId::Minus: case PunctuatorId::Star:
                case PunctuatorId::Slash: case PunctuatorId::Percent: case PunctuatorId::Amp:
                case PunctuatorId::Pipe: case PunctuatorId::Caret:
                case PunctuatorId::LeftShift: case PunctuatorId::RightShift:
                case PunctuatorId::Equal: case PunctuatorId::NotEqual: case PunctuatorId::Less:
                case PunctuatorId::Greater: case PunctuatorId::LessEqual:
                case PunctuatorId::GreaterEqual: case PunctuatorId::LogicalAnd:
                case PunctuatorId::LogicalOr:
                    return true;
                default:
                    return false;
            }
        case NodeKind::UnaryOp:
            if (e.resolved_decl) break;
            return e.punct_id == PunctuatorId::Minus || e.punct_id == PunctuatorId::Plus
                   || e.punct_id == PunctuatorId::Tilde || e.punct_id == PunctuatorId::LogicalNot;
        case NodeKind::CallExpr:
            break;
        case NodeKind::NameRef: case NodeKind::QualifiedName:
            return is_enumerator_name(e);
        default:
            return false;
    }
    const Declaration* d = e.resolved_decl;
    // `A<int>{5}`: the call has no pin, its template-id names the class.
    if (!d)
        if (const Node* t = value_category::functional_cast_target(e);
            t && t->kind == NodeKind::TemplateId) {
            const Declaration* c = t->children[0]->resolved_decl;
            return c && c->ast_node && c->ast_node->kind == NodeKind::ClassDecl;
        }
    if (!d) return false;
    if (d->kind == DeclKind::Type) return true;
    if (d->kind != DeclKind::Function) return false;
    // The one reader of a return type's category (#1052): a spelling that
    // may still be an alias FOR a reference (`std::vector<T>::reference`
    // of `v.back()`) is unknown there, never a prvalue.
    return value_category::return_type_category(value_category::decl_return_slot(*d))
           == value_category::OpCallCategory::PRValue;
}

// #2490 — how class `cls` (with its bases) converts to another type
// through a conversion function ([class.conv.fct]): `Value` when it
// declares one and every one it declares returns a non-reference (the
// result is a prvalue a reference binds as a materialised temporary,
// [dcl.init.ref]/5.3.2 and /5.4.1), `None` when it declares none, and
// `Unknown` when one returns a reference (`operator A&()` binds the
// reference directly, /5.1.2) or the class cannot be walked.
enum class ConversionFunctions { None, Value, Unknown };
ConversionFunctions conversion_functions_of(SymbolTable& st, const Declaration* cls,
                                            int depth = 0) {
    if (!cls || depth > 16) return ConversionFunctions::Unknown;
    const Scope* s = class_member_scope(st, cls);
    if (!s) return ConversionFunctions::Unknown;
    ConversionFunctions out = ConversionFunctions::None;
    for (const auto& kv : s->by_name) {
        // A conversion function is filed as `operator <target>` (with
        // the space; `operator new` / `delete` / `co_await` aside) — the
        // target spelled by `spell_conversion_target`, `&` included.
        const std::string_view k = kv.first;
        if (k.substr(0, 9) != "operator " || k == "operator new" || k == "operator new[]"
            || k == "operator delete" || k == "operator delete[]"
            || k == "operator co_await")
            continue;
        if (k.find('&') != std::string_view::npos) return ConversionFunctions::Unknown;
        out = ConversionFunctions::Value;
    }
    for (const Declaration* b : cls->bases) {
        const ConversionFunctions bc = conversion_functions_of(st, b, depth + 1);
        if (bc == ConversionFunctions::Unknown) return bc;
        if (bc == ConversionFunctions::Value) out = bc;
    }
    return out;
}

// The class a type node names (never an enumeration), or null.
const Declaration* class_named_by(SymbolTable& st, const Node* t, const Scope* at) {
    if (!t || names_enum(t)
        || (t->kind != NodeKind::NameRef && t->kind != NodeKind::TemplateId
            && t->kind != NodeKind::QualifiedName))
        return nullptr;
    const Declaration* d = class_decl_for_type(*t, st, at, st.instance_registry());
    return d && d->kind == DeclKind::Type && d->ast_node
                   && d->ast_node->kind == NodeKind::ClassDecl
               ? d
               : nullptr;
}

// #2490 — does binding a reference to `to` from an expression of type
// `from` materialise a temporary of `to` through a conversion FUNCTION?
// `from` names a class whose conversion functions all return values, and
// `to` is either a non-class type (`Cv cv; const int& r = cv;`) or a
// class `from` does not derive from (`B b; const A& r = b;` with `B::
// operator A()`), [dcl.init.ref]/5.3.2 and /5.4.1. A class pair related
// by derivation binds directly, and anything this cannot prove answers
// false (the declaration is then left alone).
bool binds_converted_class_temporary(SymbolTable& st, const Node* from, const Node* to,
                                     const Scope* at) {
    auto class_of = [&](const Node* t) { return class_named_by(st, t, at); };
    if (!from || !to) return false;
    const Declaration* from_cls = class_of(from);
    if (!from_cls) return false;
    const ConversionFunctions conv = conversion_functions_of(st, from_cls);
    if (conv == ConversionFunctions::Unknown) return false;
    const bool to_scalar = (to->kind == NodeKind::BuiltinType
                            && to->keyword_id != KeywordId::Auto
                            && to->keyword_id != KeywordId::Void)
                           || to->kind == NodeKind::PointerType || names_enum(to);
    if (to_scalar) return conv == ConversionFunctions::Value;
    const Declaration* to_cls = class_of(to);
    if (!to_cls || is_derived_from(from_cls, to_cls)) return false;
    if (conv == ConversionFunctions::Value) return true;
    // A class with no conversion function reaches an unrelated class `to`
    // through `to`'s converting constructor (`B b; const A& r = b;` with
    // `A(const B&)`, [dcl.init.ref]/5.4.1, [class.conv.ctor]/1): the
    // reference binds that temporary of `to`. Proved by the constructor
    // itself — one not `explicit` (copy-initialisation does not consider
    // those) whose first parameter is a `from` or a base of it, by value
    // or by reference, and whose later parameters all have defaults.
    const Node* body = nullptr;
    if (to_cls->ast_node)
        for (const NodePtr& c : to_cls->ast_node->children)
            if (c && c->kind == NodeKind::ClassBody) body = c.get();
    if (!body) return false;
    for (const NodePtr& m : body->children) {
        const Node* ctor = m.get();
        bool is_explicit = false;
        if (ctor && ctor->kind == NodeKind::DeclModifierList && !ctor->children.empty()) {
            for (const NodePtr& k : ctor->children)
                if (k && k->kind == NodeKind::TokenKw && k->keyword_id == KeywordId::Explicit)
                    is_explicit = true;
            ctor = ctor->children.back().get();
        }
        if (!ctor || is_explicit
            || (ctor->kind != NodeKind::CtorDef && ctor->kind != NodeKind::CtorDecl)
            || ctor->children.size() < 2 || !ctor->children[1]
            || ctor->children[1]->kind != NodeKind::ParamList
            || ctor->children[1]->children.empty())
            continue;
        const Node& params = *ctor->children[1];
        bool rest_defaulted = true;
        for (std::size_t i = 1; i < params.children.size(); ++i) {
            const Node* p = params.children[i].get();
            const bool defaulted = p && p->kind == NodeKind::ParamDecl
                && (p->children.size() >= 3
                    || (p->children.size() == 2 && p->children[1]
                        && p->children[1]->kind != NodeKind::NameRef));
            if (!defaulted) rest_defaulted = false;
        }
        const Node* p0 = params.children[0].get();
        if (!rest_defaulted || !p0 || p0->kind != NodeKind::ParamDecl || p0->is_pack
            || p0->children.empty() || !p0->children[0])
            continue;
        const Node* pt = p0->children[0].get();
        while (pt && (pt->kind == NodeKind::ReferenceType || pt->kind == NodeKind::QualifiedType)
               && !pt->children.empty())
            pt = pt->children[0].get();
        const Declaration* param_cls = class_of(pt);
        if (param_cls && param_cls != to_cls && is_derived_from(from_cls, param_cls))
            return true;
    }
    return false;
}

// #3285 — the type of `co_await E` ([expr.await]/5: that of the awaiter's
// `await_resume()`), read from the declarations before
// `rewrite_co_constructs` turns the expression into that call, or null when
// it is not known. The awaiter's type is found by `build_co_sequence`'s
// steps: the one non-template `await_transform`, the operand's own type, a
// selected `operator co_await`. `at` is the scope the names in it are read
// from.
NodePtr awaited_type(SymbolTable& st, const Node& co, const Scope* at,
                     const Declaration** resume) {
    if (co.kind == NodeKind::ParenExpr && co.children.size() == 1 && co.children[0])
        return awaited_type(st, *co.children[0], at);
    if (co.kind != NodeKind::CoAwaitExpr || co.children.empty() || !co.children[0])
        return nullptr;
    // The type of `static_cast<T&>(…).member(args)`: `T`'s lvalue is all a
    // member call's type depends on.
    auto call_on = [&](NodePtr type, std::string_view member, std::vector<NodePtr> args) {
        auto obj = make_node(NodeKind::NamedCast, co);
        obj->text = st.intern("static_cast");
        obj->keyword_id = KeywordId::StaticCast;
        obj->children.push_back(make_lvalue_ref_type(*type, co));
        obj->children.push_back(make_name_ref(st.intern("__cpplet_awaiter"), co));
        NodePtr call =
            make_call(make_member_access(std::move(obj), member, co), std::move(args), co);
        return infer_operand_type(*call, st);
    };
    NodePtr t;
    const std::vector<const Declaration*> transforms =
        class_functions(st, coro_promise_cls, "await_transform");
    if (is_await_transform_call(*co.children[0])) {
        t = infer_operand_type(*co.children[0], st);
    } else if (transforms.size() == 1 && !transforms[0]->is_template) {
        const Node* rt = declared_awaiter_type(value_category::decl_return_slot(*transforms[0]));
        if (rt) t = deep_copy(*rt);
    } else if (!transforms.empty()) {
        if (body_has_co(*co.children[0])) return nullptr;
        auto promise = make_name_ref(coro_promise_cls->name, co);
        promise->resolved_decl = const_cast<Declaration*>(coro_promise_cls);
        std::vector<NodePtr> args;
        args.push_back(deep_copy(*co.children[0]));
        t = call_on(std::move(promise), "await_transform", std::move(args));
    } else {
        const Node* e = co.children[0].get();
        while (e->kind == NodeKind::ParenExpr && e->children.size() == 1 && e->children[0])
            e = e->children[0].get();
        t = e->kind == NodeKind::CoAwaitExpr ? awaited_type(st, *e, at)
                                             : operand_or_declared_type(*e, st);
        if (!t) t = infer_type(*e, st, at);
    }
    if (!t) return nullptr;
    apply_operator_co_await(st, make_name_ref(st.intern("__cpplet_awaitable"), co), t, co);
    while (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        NodePtr inner = std::move(t->children[0]);
        t = std::move(inner);
    }
    if (!t || type_has_auto_placeholder(*t)) return nullptr;
    if (resume) {
        const auto fns = class_functions(st, class_named_by(st, strip_ref_cv(t.get()), at),
                                         "await_resume");
        *resume = fns.size() == 1 && !fns[0]->is_template ? fns[0] : nullptr;
    }
    return call_on(std::move(t), "await_resume", {});
}

// `awaited_type` of an initializer that is a `co_await` whose value is
// provably a PRVALUE; null for any other.
NodePtr awaited_prvalue_type(SymbolTable& st, const Node& init, const Scope* at) {
    NodePtr t = awaited_type(st, init, at);
    if (!t || value_category::return_type_category(t.get())
                  != value_category::OpCallCategory::PRValue)
        return nullptr;
    return t;
}

// How a reference to `to` binds a prvalue of the class type `from`
// ([dcl.init.ref]/5): `Direct` when `to` is that class or a base of it
// (/5.3.1 — the prvalue's own object is extended), `Converted` when the
// reference binds the result of a user-defined conversion, a temporary of
// type `to` (/5.3.2, /5.4.1 — the class object is not extended), and
// `Unknown` when neither is proved.
enum class ClassPrvalueBinding { Direct, Converted, Unknown };
ClassPrvalueBinding class_prvalue_binding(SymbolTable& st, const Node* from, const Node* to,
                                          const Scope* at) {
    const Declaration* from_cls = class_named_by(st, from, at);
    if (!from_cls || !to) return ClassPrvalueBinding::Unknown;
    if (binds_converted_class_temporary(st, from, to, at))
        return ClassPrvalueBinding::Converted;
    const Declaration* to_cls = class_named_by(st, to, at);
    if (to_cls && (to_cls == from_cls || is_derived_from(from_cls, to_cls)))
        return ClassPrvalueBinding::Direct;
    return ClassPrvalueBinding::Unknown;
}

// #2490 — a reference local bound to a temporary (`const int& r = f();`,
// `auto&& c = mk(3);`) extends the temporary's lifetime to its own
// ([class.temporary]/6), across every suspend point in its scope. The
// IR materialises that temporary in the resume function, where it dies at
// the next suspend, so before flattening the declaration becomes
//   `T __tmp_K = init;  R x = __tmp_K;`   (`static_cast<T&&>(__tmp_K)` for
// an rvalue reference) — the temporary is then an ordinary local, spilled
// into the frame and destroyed where `x`'s scope ends. `T` is the
// prvalue's own type (`const B& b = D(1)` keeps the whole `D`).
NodePtr split_reference_temporary(SymbolTable& st, Node& vd, Scope* func_scope,
                                  int& counter) {
    if (vd.kind != NodeKind::VarDecl || vd.children.size() < 3 || !vd.children[0]
        || !vd.children[1] || !vd.children[2]
        || vd.children[1]->kind != NodeKind::NameRef)
        return nullptr;
    // The reference type the declaration names, through an alias of one
    // (`using CR = const S&; CR r = mk();`).
    const Node* ref = vd.children[0].get();
    for (int hop = 0; ref && ref->kind != NodeKind::ReferenceType && hop < 8; ++hop)
        ref = value_category::alias_hop_through_pin(ref);
    if (!ref || ref->kind != NodeKind::ReferenceType || ref->children.empty()
        || !ref->children[0])
        return nullptr;
    auto strip = [](NodePtr t) {
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) {
            NodePtr inner = std::move(t->children[0]);
            t = std::move(inner);
        }
        return t;
    };
    NodePtr t;
    Declaration* x = find_decl_for_vardecl(func_scope, &vd);
    const Scope* at = x && x->owning_scope ? x->owning_scope : func_scope;
    NodePtr to = strip(deep_copy(*ref->children[0]));
    const bool to_auto = to && to->kind == NodeKind::BuiltinType
                         && to->keyword_id == KeywordId::Auto;
    if (NodePtr aw = awaited_prvalue_type(st, *vd.children[2], at)) {
        // #3285 — the value of a `co_await`: the same three cases as a
        // call's prvalue below, each taken only when proved. The type the
        // reference refers to is read through its aliases (`using I = int;
        // const I& r = co_await CA{4};` converts like `const int&`).
        const bool constrained = to && to->kind == NodeKind::ConstrainedAutoType;
        if (!to || (!to_auto && !constrained && type_has_auto_placeholder(*to)))
            return nullptr;
        NodePtr p = strip(std::move(aw));
        const Node* from = strip_ref_cv_alias(p.get());
        const Node* target = strip_ref_cv_alias(to.get());
        if (!from || !target) return nullptr;
        const bool from_scalar = from->kind == NodeKind::BuiltinType
                                 || from->kind == NodeKind::PointerType || names_enum(from);
        if (to_auto || constrained) {
            if (!from_scalar && !class_named_by(st, from, at)) return nullptr;
            t = std::move(p);
        } else if (from_scalar) {
            // [dcl.init.ref]/5.4: a temporary of the referenced type,
            // through a converting constructor for a class one.
            if (target->kind != NodeKind::BuiltinType && target->kind != NodeKind::PointerType
                && !names_enum(target) && !class_named_by(st, target, at))
                return nullptr;
            t = std::move(to);
        } else {
            switch (class_prvalue_binding(st, from, target, at)) {
                case ClassPrvalueBinding::Direct: t = std::move(p); break;
                case ClassPrvalueBinding::Converted: t = std::move(to); break;
                case ClassPrvalueBinding::Unknown: return nullptr;
            }
        }
    } else if (is_prvalue_init(*vd.children[2])) {
        // A prvalue of NON-CLASS type binds a temporary of the REFERENCED
        // type ([dcl.init.ref]/5.4.2: `const long& r = 3;` → a `long`; a
        // same-type one is the same either way), so a deduced `auto`
        // aside that is the temporary's type; a class prvalue keeps its
        // own (`const B& b = D(1)` holds the whole `D`).
        NodePtr p = strip(operand_or_declared_type(*vd.children[2], st));
        const bool non_class = is_enumerator_name(*vd.children[2])
            || (p && (p->kind == NodeKind::BuiltinType || p->kind == NodeKind::PointerType
                      || names_enum(p.get())));
        // A class prvalue bound to a reference to a NON-class type
        // (`const int& r = Cv{};`) binds the result of its conversion
        // function, a temporary of the referenced type ([dcl.init.ref]/5.3.2,
        // /5.4.1) — not the class object.
        // Its name may be an alias (`using I = int; const I& r = Cv{};`).
        const Node* target = to_auto ? nullptr : strip_ref_cv_alias(to.get());
        const bool to_non_class = target
            && ((target->kind == NodeKind::BuiltinType
                 && target->keyword_id != KeywordId::Auto)
                || target->kind == NodeKind::PointerType || names_enum(target));
        // A class prvalue bound to a reference to a class it does not
        // derive from (`A&& r = B{7};` with `B::operator A()`) binds the
        // conversion function's result, a temporary of the referenced
        // class ([dcl.init.ref]/5.3.2).
        const bool converted = !to_auto && !non_class && !to_non_class
            && binds_converted_class_temporary(st, p.get(), to.get(), at);
        t = (non_class || to_non_class || converted) && !to_auto ? std::move(to)
                                                                  : std::move(p);
    } else if (vd.children[2]->kind == NodeKind::StringLit && to && !to_auto
               && (to->kind == NodeKind::NameRef || to->kind == NodeKind::TemplateId
                   || to->kind == NodeKind::QualifiedName)
               && !names_enum(to.get())) {
        // A string literal bound to a reference to a CLASS (`const
        // std::string& s = "abc";`): the converting constructor's
        // temporary, of the referenced class ([dcl.init.ref]/5.4.1).
        t = std::move(to);
    } else if (vd.children[2]->kind == NodeKind::NameRef
               || value_category::is_lvalue_expr_shape(*vd.children[2])) {
        // [dcl.init.ref]/5.4.2 — an lvalue of ANOTHER arithmetic type
        // (`const long& r = k;` with `int k`), or of an enumeration
        // (`const int& r = e;`): the reference binds a temporary of the
        // referenced type, copy-initialised from it. So does an lvalue of
        // a class converted by its conversion function (`const int& r =
        // cv;`, `const A& r = b;`, /5.3.2), and an array bound to a
        // reference to a pointer (`const int* const& p = arr;`: the
        // array-to-pointer conversion's prvalue, /5.4.2). Any lvalue, not
        // only a name: a member (`o.b`) or a dereference (`*p`) converts
        // the same way.
        NodePtr from = strip(operand_or_declared_type(*vd.children[2], st));
        // A member or a dereference of a local of a nested block: typed
        // from the scope the reference is declared in, where the names
        // it reads are visible.
        if (!from && x && x->owning_scope)
            from = strip(infer_type(*vd.children[2], st, x->owning_scope));
        auto arith = [](const Node* b) {
            return b && b->kind == NodeKind::BuiltinType && b->keyword_id != KeywordId::Auto
                   && b->keyword_id != KeywordId::Void;
        };
        if (to && !to_auto
            && (binds_converted_class_temporary(st, from.get(), to.get(), at)
                || (from && from->kind == NodeKind::ArrayType
                    && to->kind == NodeKind::PointerType)))
            t = std::move(to);
        else if (arith(to.get())
            && ((arith(from.get())
                 && (from->keyword_id != to->keyword_id
                     || builtin_identity_modifiers(from->keyword_id, from->type_modifiers)
                            != builtin_identity_modifiers(to->keyword_id, to->type_modifiers)))
                || names_enum(from.get())))
            t = std::move(to);
    }
    if (!t) return nullptr;
    if (!x || x->is_static_local || !x->owning_scope) return nullptr;
    if (!t || t->kind == NodeKind::ArrayType || t->kind == NodeKind::ReferenceType
        || (t->kind == NodeKind::BuiltinType
            && (t->keyword_id == KeywordId::Auto || t->keyword_id == KeywordId::Void)))
        return nullptr;
    std::string_view name = st.intern("__tmp_" + std::to_string(counter++));
    const bool rvalue_ref = ref->punct_id == PunctuatorId::LogicalAnd;
    NodePtr cast_type = rvalue_ref ? deep_copy(*t) : nullptr;
    NodePtr tmp = make_var_decl(std::move(t), name, std::move(vd.children[2]), vd);
    Declaration* td = st.make_declaration(name, DeclKind::Variable, x->owning_scope, tmp.get());
    td->location = vd.start_loc;
    auto use = make_name_ref(name, vd);
    use->resolved_decl = td;
    if (rvalue_ref) {
        auto rr = make_node(NodeKind::ReferenceType, vd);
        rr->punct_id = PunctuatorId::LogicalAnd;
        rr->children.push_back(std::move(cast_type));
        auto cast = make_node(NodeKind::NamedCast, vd);
        cast->text = st.intern("static_cast");
        cast->keyword_id = KeywordId::StaticCast;
        cast->children.push_back(std::move(rr));
        cast->children.push_back(std::move(use));
        vd.children[2] = std::move(cast);
    } else {
        vd.children[2] = std::move(use);
    }
    return tmp;
}

// Split every structured binding of a statement list that can hold a
// suspend point (a block with a co_* in it — the only blocks flattening
// splices into the frame-spilled top level) and of the init-statement of
// an `if` / `switch` that does (`if (auto [a, b] = p; a < b) { co_yield … }`
// — the header Block becomes `{ E __sb_K = p; auto& [a, b] = __sb_K; }`,
// which `header_is_flattenable` lifts as a whole).
void split_structured_bindings(SymbolTable& st, Node& n, Scope* func_scope,
                               int& counter) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    auto split_list = [&](Node& list) {
        for (std::size_t i = 0; i < list.children.size(); ++i) {
            if (!list.children[i]) continue;
            NodePtr vd = split_structured_binding(st, *list.children[i], func_scope,
                                                  counter);
            if (!vd)
                vd = split_reference_temporary(st, *list.children[i], func_scope, counter);
            if (vd) {
                list.children.insert(list.children.begin() + static_cast<std::ptrdiff_t>(i),
                                     std::move(vd));
                ++i;
            }
        }
    };
    if (n.kind == NodeKind::Block && body_has_co(n)) split_list(n);
    // The parser parks a structured-binding init-statement in a Block.
    if ((n.kind == NodeKind::IfStmt || n.kind == NodeKind::SwitchStmt)
        && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::Block && header_decl(n) && body_has_co(n))
        split_list(*n.children[0]);
    // A reference bound to a temporary by an init-statement: `if (S&& s =
    // mk(); …)` declares the temporary in the same header, `for (S&& s =
    // mk(); …)` in a block around the loop. A condition declaration `if
    // (S&& s = mk())` is `if (S&& s = mk(); s)` ([stmt.if]/3).
    if ((n.kind == NodeKind::IfStmt || n.kind == NodeKind::SwitchStmt) && header_decl(n)
        && n.children[0]->kind == NodeKind::VarDecl && body_has_co(n)) {
        const bool init_stmt = n.children.size() >= 3 && n.children[1]
                               && rules::is_expr_kind(n.children[1]->kind);
        NodePtr cond = init_stmt ? nullptr : condition_decl_ref(st, n, *n.children[0]);
        NodePtr tmp = init_stmt || cond
            ? split_reference_temporary(st, *n.children[0], func_scope, counter) : nullptr;
        if (tmp) {
            if (cond) n.children.insert(n.children.begin() + 1, std::move(cond));
            auto header = make_block(*n.children[0]);
            header->children.push_back(std::move(tmp));
            header->children.push_back(std::move(n.children[0]));
            n.children[0] = std::move(header);
        }
    }
    for (NodePtr& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::ForStmt && !c->children.empty() && c->children[0]
            && c->children[0]->kind == NodeKind::VarDecl && body_has_co(*c)) {
            if (NodePtr tmp =
                    split_reference_temporary(st, *c->children[0], func_scope, counter)) {
                auto around = make_block(*c);
                around->children.push_back(std::move(tmp));
                around->children.push_back(std::move(c));
                c = std::move(around);
            }
        }
        split_structured_bindings(st, *c, func_scope, counter);
    }
}

// #2624 — a structured binding's name is an lvalue naming a subobject of
// the hidden `e` ([dcl.struct.bind]/1), which the IR declares as a
// reference variable bound by the declaration — a resume-function local,
// gone at the next suspend point. So each name of a REFERENCE-form
// binding at the top level (`split_structured_binding` turned the object
// form into one, whose `e` is a frame local) gets a reference member,
// bound right after the declaration by `__frame->__local_a_K = a;` (a
// constructing store: `lower_init_store` binds a reference member), and
// every other use of the name reads the member (`spilled`). The stores
// are emitted by `bind_spilled_bindings` once the body's names are
// rewritten, so their own `a` still names the declaration's variable.
struct BindingStore {
    const Node* sbd;
    std::string_view field;
    Declaration* decl;
};

void spill_structured_binding(SymbolTable& st, Node& sbd, Scope* search_root,
                              Node* frame_body, Scope* frame_scope,
                              std::vector<SpilledLocal>& spilled,
                              std::vector<BindingStore>& binding_stores,
                              int& local_counter) {
    if (!frame_body || sbd.children.empty() || !sbd.children[0]
        || sbd.children[0]->kind != NodeKind::ReferenceType)
        return;
    const std::vector<Declaration*> names = binding_decls(search_root, sbd);
    if (names.empty()) return;
    for (const Declaration* d : names)
        if (!d->synthesized_type) return;
    for (Declaration* d : names) {
        for (const SpilledLocal& s : spilled)
            if (s.decl == d) return;
    }
    for (Declaration* d : names) {
        const Node* t = d->synthesized_type.get();
        if (t->kind == NodeKind::ReferenceType && !t->children.empty() && t->children[0])
            t = t->children[0].get();
        auto member_type = make_node(NodeKind::ReferenceType, sbd);
        member_type->punct_id = PunctuatorId::Amp;
        member_type->children.push_back(deep_copy(*t));
        std::string_view fld = st.intern("__local_" + std::string(d->name) + "_"
                                         + std::to_string(local_counter++));
        if (!add_awaiter_field(st, frame_body, member_type.get(), fld, sbd)) return;
        Node& member = *frame_body->children.back();
        member.is_init_assign = true;
        if (frame_scope)
            st.make_declaration(fld, DeclKind::Variable, frame_scope, &member)->location =
                sbd.start_loc;
        spilled.push_back({d, fld});
        binding_stores.push_back({&sbd, fld, d});
    }
}

// The body of the `try` statement `s`, or null.
Node* try_body(Node& s) {
    if (s.kind != NodeKind::TryStmt || s.children.empty()) return nullptr;
    Node* b = s.children[0].get();
    return b && b->kind == NodeKind::Block ? b : nullptr;
}

// The compound statement of each handler of the `try` statement `s` (a
// CatchClause's last child), in order; none for any other statement.
std::vector<NodePtr*> handler_bodies(Node& s) {
    std::vector<NodePtr*> out;
    if (s.kind != NodeKind::TryStmt) return out;
    for (NodePtr& c : s.children) {
        if (!c || c->kind != NodeKind::CatchClause || c->children.empty()) continue;
        NodePtr& b = c->children.back();
        if (b && b->kind == NodeKind::Block) out.push_back(&b);
    }
    return out;
}

void bind_spilled_bindings(Node& body, const std::vector<BindingStore>& stores,
                           Declaration* frame_decl) {
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        if (!body.children[i]) continue;
        // A `try` body's or a handler's bindings, and those of the blocks
        // inside a handler, were spilled there (`spill_locals`).
        const Node* c = body.children[i].get();
        if (c->kind != NodeKind::StructuredBindingDecl || body.kind != NodeKind::Block) {
            switch (c->kind) {
                case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
                case NodeKind::DtorDef: case NodeKind::ClassDecl:
                    break;
                default:
                    bind_spilled_bindings(*body.children[i], stores, frame_decl);
                    break;
            }
            continue;
        }
        std::size_t at = i + 1;
        for (const BindingStore& b : stores) {
            if (b.sbd != c) continue;
            auto assign = make_node(NodeKind::BinaryOp, *c);
            assign->punct_id = PunctuatorId::Assign;
            assign->is_init_assign = true;
            assign->children.push_back(
                make_arrow_access(frame_ref(frame_decl, *c), b.field, *c));
            auto nm = make_name_ref(b.decl->name, *c);
            nm->resolved_decl = b.decl;
            assign->children.push_back(std::move(nm));
            body.children.insert(body.children.begin() + static_cast<std::ptrdiff_t>(at++),
                                 make_expr_stmt(std::move(assign), *c));
        }
        i = at - 1;
    }
}

void spill_locals(SymbolTable& st, Node& body, Scope* search_root,
                    Node* frame_body, Scope* frame_scope,
                    Declaration* frame_decl,
                    std::vector<SpilledLocal>& spilled,
                    std::vector<BindingStore>& binding_stores,
                    int& local_counter, bool only_constants = false);

// Does `n` name a constant that moved to the frame?
bool names_spilled_constant(const Node& n, const std::vector<SpilledLocal>& spilled) {
    for (const SpilledLocal& s : spilled)
        if (s.constant && n.kind == NodeKind::NameRef && n.resolved_decl == s.decl) return true;
    for (const NodePtr& c : n.children)
        if (c && names_spilled_constant(*c, spilled)) return true;
    return false;
}

// A constant of a block without a suspension whose initializer names one
// that moved to the frame moves too, so that its own initializer can still
// be evaluated as it was written.
void spill_nested_constants(SymbolTable& st, Node& n, Scope* search_root, Node* frame_body,
                            Scope* frame_scope, Declaration* frame_decl,
                            std::vector<SpilledLocal>& spilled,
                            std::vector<BindingStore>& binding_stores, int& local_counter) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl: case NodeKind::VarDecl:
            return;
        default:
            break;
    }
    if (n.kind == NodeKind::Block)
        spill_locals(st, n, search_root, frame_body, frame_scope, frame_decl, spilled,
                     binding_stores, local_counter, true);
    for (NodePtr& c : n.children)
        if (c)
            spill_nested_constants(st, *c, search_root, frame_body, frame_scope, frame_decl,
                                   spilled, binding_stores, local_counter);
}

// The locals of the compound statement `blk` inside a handler that holds
// a `co_return` (`spill_locals`), and of every block nested in it that
// holds one as well — a handler is not flattened, so those blocks are
// still where the source put them. A block without a `co_return` keeps
// plain locals: no jump to `__coro_final` leaves it.
void spill_handler_locals(SymbolTable& st, Node& blk, Scope* search_root,
                          Node* frame_body, Scope* frame_scope,
                          Declaration* frame_decl,
                          std::vector<SpilledLocal>& spilled,
                          std::vector<BindingStore>& binding_stores,
                          int& local_counter) {
    spill_locals(st, blk, search_root, frame_body, frame_scope, frame_decl, spilled,
                 binding_stores, local_counter);
    std::function<void(Node&)> nested = [&](Node& n) {
        switch (n.kind) {
            case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
            case NodeKind::DtorDef: case NodeKind::ClassDecl:
            case NodeKind::TryStmt:   // `spill_locals` walked it
                return;
            default:
                break;
        }
        for (NodePtr& c : n.children) {
            if (!c || !body_has_co(*c)) continue;
            if (c->kind == NodeKind::Block && header_decl(n) != c.get())
                spill_handler_locals(st, *c, search_root, frame_body, frame_scope,
                                     frame_decl, spilled, binding_stores, local_counter);
            else
                nested(*c);
        }
    };
    nested(blk);
}

// Walk top-level user-body statements. For each VarDecl found,
// add a matching heap-frame field, replace the VarDecl with an
// assignment to the field (or drop if no init), and record the
// (Declaration, field_name) so a follow-up NameRef rewrite can
// route references through the frame. With spilling, the local's
// value survives across suspends.
void spill_locals(SymbolTable& st, Node& body, Scope* search_root,
                    Node* frame_body, Scope* frame_scope,
                    Declaration* frame_decl,
                    std::vector<SpilledLocal>& spilled,
                    std::vector<BindingStore>& binding_stores,
                    int& local_counter, bool only_constants) {
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        if (!body.children[i]) continue;
        Node& stmt = *body.children[i];
        if (only_constants) {
            const NodePtr* slot = frame_local_decl(body.children[i]);
            const Declaration* d = slot ? find_decl_for_vardecl(search_root, slot->get()) : nullptr;
            if (!d || !is_constant_local(*d, **slot) || !names_spilled_constant(**slot, spilled))
                continue;
        } else if (stmt.kind == NodeKind::StructuredBindingDecl) {
            spill_structured_binding(st, stmt, search_root, frame_body, frame_scope,
                                     spilled, binding_stores, local_counter);
            continue;
        }
        // The body of a `try` that holds a suspend point is a statement
        // list of its own that flattening leaves in place: its locals
        // live across its suspend points like the top level's.
        //
        // A handler holds none ([expr.await]/2), but it may hold a
        // `co_return`, whose `goto __coro_final` ends the locals it leaves
        // in its own explicit order (`mark_local_lifetime_ends`), innermost
        // first: a plain local of the handler would only die when that
        // `goto` leaves its scope — after the frame locals around the
        // `try` the jump has already ended. So the locals of a handler
        // with a `co_return` in it, and of each block inside it on the way
        // to one, are spilled too (`spill_handler_locals`).
        if (stmt.kind == NodeKind::TryStmt) {
            if (Node* tb = try_body(stmt); tb && body_has_co(*tb))
                spill_locals(st, *tb, search_root, frame_body, frame_scope,
                             frame_decl, spilled, binding_stores, local_counter);
            for (NodePtr* hb : handler_bodies(stmt))
                if (body_has_co(**hb))
                    spill_handler_locals(st, **hb, search_root, frame_body, frame_scope,
                                         frame_decl, spilled, binding_stores,
                                         local_counter);
            continue;
        }
        NodePtr* slot = frame_local_decl(body.children[i]);
        if (!slot) continue;
        Node& c = **slot;
        if (c.children.size() < 2) continue;
        if (c.children[1]->kind != NodeKind::NameRef) continue;
        const std::string_view orig_name = c.children[1]->text;
        Declaration* d = find_decl_for_vardecl(search_root, &c);
        if (!d) continue;
        // Skip if we've already spilled this Declaration (e.g.,
        // the same VarDecl came through multiple flatten levels).
        bool dup = false;
        for (const SpilledLocal& s : spilled) {
            if (s.decl == d) { dup = true; break; }
        }
        if (dup) continue;
        const bool constant = is_constant_local(*d, c);
        if (constant
            && std::find(constants_kept_local.begin(), constants_kept_local.end(), d)
                   != constants_kept_local.end())
            continue;

        std::string fld_raw = "__local_" + std::string(orig_name)
            + "_" + std::to_string(local_counter++);
        std::string_view fld = st.intern(fld_raw);
        // A REFERENCE local's member is only its binding: every use of
        // the local's name is an lvalue whatever its `&` / `&&`, and the
        // resolved tree keeps the spelled `&&` of `auto&& x = lvalue`
        // (an lvalue reference, #2505 review F1) — so the member is an
        // lvalue reference, which reads as the name does.
        NodePtr member_type = deep_copy(*c.children[0]);
        if (member_type->kind == NodeKind::ReferenceType)
            member_type->punct_id = PunctuatorId::Amp;
        if (!add_awaiter_field(st, frame_body, member_type.get(),
                                 fld, c)) {
            continue;
        }
        // The member is constructed by this declaration (in place, every
        // time it is reached), never by the frame's default constructor
        // (ast.h `is_init_assign` on a frame member VarDecl, ir `Field::
        // constructed_by_owner`).
        if (!frame_body->children.empty() && frame_body->children.back())
            frame_body->children.back()->is_init_assign = true;
        // The member is declared in the frame class's scope too: the
        // `__frame->field` every use of the local becomes is then a
        // member access the lowering can type (`infer_type`) — an
        // overloaded operator on a local of a class TEMPLATE type
        // (`*m` for a `std::unique_ptr<int> m`) re-finds its instance
        // operator through the operand's type, and an undeclared member
        // left it the built-in `*` of a class object (#2095).
        if (frame_scope && !frame_body->children.empty()
            && frame_body->children.back()
            && frame_body->children.back()->kind == NodeKind::VarDecl) {
            Declaration* fd = st.make_declaration(
                fld, DeclKind::Variable, frame_scope,
                frame_body->children.back().get());
            fd->location = c.start_loc;
        }
        spilled.push_back({d, fld, constant});

        {
            // Replace `T name = init;` (or a bare `T name;`) with
            // `__frame->field = <decl>;`:
            // the declaration itself is the store's right operand, so
            // the IR lowering builds the local by its OWN route (every
            // initializer form — direct, copy, list — with its
            // constructor pick and its copy elision) and constructs it
            // IN the frame member (ir `lower_init_store`, #2095). An
            // `__frame->field = init;` assignment lost the form (`D d(42)`
            // became copy-initialisation from `42`) and stored an image
            // of a temporary (a self-pointer kept naming the temporary).
            auto decl = std::move(*slot);
            if (constant) {
                // The store takes a copy: its names become frame members,
                // which a constant expression cannot read.
                NodePtr copy = deep_copy(*decl);
                copy->children[1]->text = st.intern("__coro_" + std::string(fld));
                st.make_declaration(copy->children[1]->text, DeclKind::Variable,
                                    d->owning_scope, copy.get())
                    ->location = decl->start_loc;
                constant_local_decls.push_back(std::move(decl));
                decl = std::move(copy);
            }
            auto assign = make_node(NodeKind::BinaryOp, *decl);
            assign->punct_id = PunctuatorId::Assign;
            // #2070 — still the declaration's INITIALIZATION (ast.h).
            assign->is_init_assign = true;
            assign->children.push_back(
                make_arrow_access(frame_ref(frame_decl, *decl), fld, *decl));
            const Node& src = *decl;
            assign->children.push_back(std::move(decl));
            body.children[i] = make_expr_stmt(std::move(assign), src);
        }
    }
}

// #3240 — a spilled local whose type is a placeholder deduced from a
// `co_await` (`auto w = co_await Aw{4};`, the if-init `if (auto v =
// co_await e; v > 3)`): the resolve walk could not type the `co_await`, so
// both the declaration and its frame member kept `auto`, and the frame
// had no layout. Once `rewrite_co_constructs` has turned the `co_await`
// into the awaiter's `await_resume()` call, the declaration is deduced by
// the walk's own rule ([dcl.spec.auto]/[expr.await]/5: the type of the
// co_await expression is `await_resume()`'s), and the member takes the
// deduced type the way `spill_locals` copies a spelled one.
//
// The awaiter members (`add_awaiter_field`) are declared in the frame
// class's scope first, as `spill_locals` declares a local's member, so
// `__frame->__awaiter_K.await_resume()` is a member access `infer_type`
// can follow. Only a coroutine with such a placeholder local gets them.
void deduce_spilled_placeholders(SymbolTable& st, Node& frame_body, Scope* frame_scope,
                                 const std::vector<SpilledLocal>& spilled) {
    bool declared_awaiters = false;
    for (const SpilledLocal& s : spilled) {
        Node* vd = const_cast<Node*>(s.decl ? s.decl->ast_node : nullptr);
        if (!vd || vd->kind != NodeKind::VarDecl || vd->children.size() < 3
            || !vd->children[0] || !vd->children[2])
            continue;
        Node* member = nullptr;
        for (NodePtr& m : frame_body.children)
            if (m && m->kind == NodeKind::VarDecl && m->children.size() >= 2
                && m->children[1] && m->children[1]->text == s.field_name)
                member = m.get();
        if (!member || !member->children[0]
            || !type_has_auto_placeholder(*member->children[0]))
            continue;
        if (!declared_awaiters && frame_scope) {
            declared_awaiters = true;
            for (NodePtr& m : frame_body.children) {
                if (!m || m->kind != NodeKind::VarDecl || m->children.size() < 2
                    || !m->children[1] || m->children[1]->text.substr(0, 10) != "__awaiter_"
                    || frame_scope->find_direct(m->children[1]->text))
                    continue;
                st.make_declaration(m->children[1]->text, DeclKind::Variable, frame_scope,
                                    m.get())
                    ->location = m->start_loc;
            }
        }
        if (type_has_auto_placeholder(*vd->children[0])
            && !resolve_auto_var_decl(*vd, st, coro_user_body_scope)
            && !(coro_resume_scope && resolve_auto_var_decl(*vd, st, coro_resume_scope)))
            continue;
        if (type_has_auto_placeholder(*vd->children[0])) continue;
        NodePtr t = deep_copy(*vd->children[0]);
        if (t->kind == NodeKind::ReferenceType) {
            t->punct_id = PunctuatorId::Amp;
            // A reference bound to a SCALAR prvalue (`auto&& f = co_await
            // V{4};`, `const auto& c = …` over an `int await_resume()`)
            // binds a temporary whose lifetime is the reference's
            // ([class.temporary]/6): the member holds that temporary
            // itself, a copy of the value, and every use of the name reads
            // it. Bound as a reference, it named the resume function's
            // temporary, released at the next suspension.
            NodePtr init_t = infer_operand_type(*vd->children[2], st);
            if (init_t && !t->children.empty() && t->children[0]
                && (init_t->kind == NodeKind::BuiltinType
                    || init_t->kind == NodeKind::PointerType)
                && !(init_t->kind == NodeKind::BuiltinType
                     && (init_t->keyword_id == KeywordId::Void
                         || init_t->keyword_id == KeywordId::Auto))) {
                NodePtr held = deep_copy(*t->children[0]);
                if (held->kind == NodeKind::QualifiedType && !held->children.empty()) {
                    NodePtr inner = std::move(held->children[0]);
                    held = std::move(inner);
                }
                if (held && (held->kind == NodeKind::BuiltinType
                             || held->kind == NodeKind::PointerType))
                    t = std::move(held);
            }
        }
        member->children[0] = std::move(t);
    }
}

// Walk `node`, replacing NameRefs whose resolved_decl is in
// `spilled` with `__frame->field`. In a constant expression (`constant`) a
// name that may be used there keeps naming its declaration.
void rewrite_local_refs(Node& node,
                          const std::vector<SpilledLocal>& spilled,
                          Declaration* frame_decl, bool constant = false);

bool names_declaration(const Node& n, const Declaration* d) {
    return (n.kind == NodeKind::NameRef && n.resolved_decl == d)
           || std::any_of(n.children.begin(), n.children.end(),
                          [&](const NodePtr& c) { return c && names_declaration(*c, d); });
}

// A constant expression that stays in the resume function names a scalar
// constant of the frame by its value (`constants_kept_local`), unless the
// initializer names the constant itself (`constexpr int k = sizeof(k);`).
void name_constants_by_value(NodePtr& e, const std::vector<SpilledLocal>& spilled) {
    if (!e) return;
    for (const SpilledLocal& s : spilled) {
        if (!s.constant || e->kind != NodeKind::NameRef || e->resolved_decl != s.decl) continue;
        const Node& vd = *s.decl->ast_node;
        if (!is_scalar_constant_type(vd.children[0].get())) return;
        const Node* t = strip_cv_alias(vd.children[0].get());
        const Node* init = vd.children[2].get();
        if ((init->kind == NodeKind::InitList || init->kind == NodeKind::ParenExpr)
            && init->children.size() == 1)
            init = init->children[0].get();
        if (!init || init->kind == NodeKind::InitList || names_declaration(*init, s.decl)) return;
        auto cast = make_node(NodeKind::NamedCast, *e);
        cast->text = "static_cast";
        cast->keyword_id = KeywordId::StaticCast;
        cast->children.push_back(deep_copy(*t));
        cast->children.push_back(deep_copy(*init));
        name_constants_by_value(cast->children[1], spilled);
        e = std::move(cast);
        return;
    }
    if (e->kind == NodeKind::LambdaExpr) return;
    for (NodePtr& c : e->children) name_constants_by_value(c, spilled);
}

void rewrite_local_refs(Node& node,
                          const std::vector<SpilledLocal>& spilled,
                          Declaration* frame_decl, bool constant) {
    bool is_static = false;
    if (NodePtr* init = constant_declaration_init(node, is_static))
        name_constants_by_value(*init, spilled);
    if (is_immediate_call(node))
        for (NodePtr& c : node.children) name_constants_by_value(c, spilled);
    switch (node.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
            return;
        default:
            break;
    }
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (!node.children[i]) continue;
        // A spilled declaration kept as its frame store's right operand
        // (`spill_locals`): its declarator is the name being declared,
        // not a use of it.
        if (node.kind == NodeKind::VarDecl && i == 1) continue;
        // …and a structured binding's names are the names it declares.
        if (node.kind == NodeKind::StructuredBindingDecl && i == 1) continue;
        Node& c = *node.children[i];
        // `decltype(x)` of an unparenthesised name is the type x is
        // DECLARED with ([dcl.type.decltype]/1.3): the declaration's, never
        // its member's — a reference local's member is an lvalue reference
        // (`spill_locals`), so `auto&& f = co_await V{4};` read `int&`.
        if (node.kind == NodeKind::DecltypeExpr && c.kind == NodeKind::NameRef) continue;
        if (c.kind == NodeKind::NameRef && c.resolved_decl) {
            for (const SpilledLocal& s : spilled) {
                if (c.resolved_decl == s.decl) {
                    if (s.constant && (constant || is_constant_expression_place(node, i))) break;
                    node.children[i] = make_arrow_access(
                        frame_ref(frame_decl, c), s.field_name, c);
                    break;
                }
            }
            continue;
        }
        rewrite_local_refs(c, spilled, frame_decl,
                           constant || is_constant_expression_place(node, i));
    }
}

// `__frame-><member>`: the member's name, or empty for any other `e`.
std::string_view frame_member_named(const Node* e) {
    if (!e || e->kind != NodeKind::MemberAccess || e->punct_id != PunctuatorId::Arrow
        || e->children.size() < 2 || !e->children[1])
        return {};
    return e->children[1]->text;
}

// The frame member the statement `s` constructs a spilled local in
// (`spill_locals`' `__frame->member = <the declaration>;`), or empty.
std::string_view member_constructed_by(const Node& s) {
    if (s.kind != NodeKind::ExprStmt || s.children.size() != 1 || !s.children[0])
        return {};
    const Node& store = *s.children[0];
    if (!store.is_init_assign || store.children.size() != 2 || !store.children[1]
        || store.children[1]->kind != NodeKind::VarDecl)
        return {};
    return frame_member_named(store.children[0].get());
}

// #2613 — which spilled locals are ALIVE is not a static fact of the
// flattened body where an exception escapes it or where
// `coroutine_handle::destroy()` destroys the coroutine at a suspend
// point ([dcl.fct.def.coroutine]/12: the automatic objects in scope
// there are destroyed, in reverse order of construction). So each
// spilled local that may have a destructor gets a frame flag
// `int __alive_<member> = 0;`, set by the store that constructs it in its
// member (`spill_locals`) and cleared by each of its lifetime ends
// (`mark_local_lifetime_ends`); the resume function's unwind entry
// (`build_resume_body`, state `coroutine_frame::kStateUnwind`) destroys
// the flagged ones in reverse declaration order — the construction order
// of locals alive together, since each one's scope encloses the next one's
// declaration. A reference, scalar, pointer or scalar-array local has no flag:
// its lifetime end destroys nothing (lower_stmt.cpp). Returns the
// flagged members in declaration order.
std::vector<std::string_view> add_liveness_flags(
        SymbolTable& st, Node& user_body, const std::vector<SpilledLocal>& spilled,
        Node* frame_body, Scope* frame_scope, Declaration* frame_decl) {
    std::vector<std::string_view> flagged;
    if (!frame_body) return flagged;
    std::unordered_map<std::string_view, std::string_view> flag_of;
    for (const SpilledLocal& s : spilled) {
        const Node* member = nullptr;
        for (const NodePtr& m : frame_body->children)
            if (m && m->kind == NodeKind::VarDecl && m->children.size() >= 2
                && m->children[1] && m->children[1]->text == s.field_name) {
                member = m.get();
                break;
            }
        if (!member || !member->children[0]) continue;
        // #2614 — an array is judged by its element type: one of class
        // type has elements to destroy.
        const Node* tp = member->children[0].get();
        while (tp && tp->kind == NodeKind::ArrayType && !tp->children.empty())
            tp = tp->children[0].get();
        if (!tp) continue;
        const Node& t = *tp;
        if (t.kind == NodeKind::ReferenceType || t.kind == NodeKind::PointerType
            || t.kind == NodeKind::MemberPointerType || t.kind == NodeKind::ArrayType
            || (t.kind == NodeKind::BuiltinType && t.keyword_id != KeywordId::Auto))
            continue;
        std::string_view flag = st.intern("__alive_" + std::string(s.field_name));
        auto vd = make_node(NodeKind::VarDecl, *member);
        auto int_t = make_node(NodeKind::BuiltinType, *member);
        int_t->keyword_id = KeywordId::Int;
        vd->children.push_back(std::move(int_t));
        vd->children.push_back(make_name_ref(flag, *member));
        vd->children.push_back(make_state_value(0, *member));
        Node& vd_ref = *vd;
        frame_body->children.push_back(std::move(vd));
        if (frame_scope)
            st.make_declaration(flag, DeclKind::Variable, frame_scope, &vd_ref)
                ->location = member->start_loc;
        flag_of[s.field_name] = flag;
        flagged.push_back(s.field_name);
    }
    if (flagged.empty()) return flagged;
    auto flag_store = [&](std::string_view flag, int v, const Node& src) {
        auto assign = make_node(NodeKind::BinaryOp, src);
        assign->punct_id = PunctuatorId::Assign;
        assign->children.push_back(make_arrow_access(frame_ref(frame_decl, src), flag, src));
        assign->children.push_back(make_state_value(v, src));
        return make_expr_stmt(std::move(assign), src);
    };
    std::function<void(Node&)> walk = [&](Node& n) {
        switch (n.kind) {
            case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
            case NodeKind::DtorDef: case NodeKind::ClassDecl:
                return;
            default:
                break;
        }
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            NodePtr& c = n.children[i];
            if (!c) continue;
            std::string_view member;
            int v = 0;
            if (c->kind == NodeKind::ExprStmt && c->ends_spilled_local
                && c->children.size() == 1) {
                member = frame_member_named(c->children[0].get());
            } else if (member = member_constructed_by(*c); !member.empty()) {
                v = 1;
            } else {
                walk(*c);
                continue;
            }
            auto f = flag_of.find(member);
            if (f == flag_of.end()) continue;
            NodePtr store = flag_store(f->second, v, *c);
            // Raised after the construction, cleared BEFORE the
            // destruction: a destructor that exits by an exception has
            // ended its object's lifetime ([basic.life]/1), so the unwind
            // entry must not destroy it again (#3212).
            const bool ends = v == 0;
            if (n.kind == NodeKind::Block) {
                n.children.insert(n.children.begin()
                                      + static_cast<std::ptrdiff_t>(ends ? i : i + 1),
                                  std::move(store));
                ++i;
            } else {
                auto block = make_block(*c);
                if (ends) block->children.push_back(std::move(store));
                block->children.push_back(std::move(c));
                if (!ends) block->children.push_back(std::move(store));
                c = std::move(block);
            }
        }
    };
    walk(user_body);
    return flagged;
}

// `if (__frame->__alive_m) { __frame->__alive_m = 0; <m ends>; }` for a
// flagged member `m` (`add_liveness_flags`). The flag is cleared first, as
// at a scope's end: a destructor that exits by an exception has ended its
// object's lifetime, and the unwind entry is entered again for the rest
// (`Machine::coro_unwind`, #3212).
NodePtr end_if_alive(SymbolTable& st, Declaration* frame_decl,
                     std::string_view member, const Node& src) {
    std::string_view flag = st.intern("__alive_" + std::string(member));
    auto end = make_node(NodeKind::ExprStmt, src);
    end->ends_spilled_local = true;
    end->children.push_back(make_arrow_access(frame_ref(frame_decl, src), member, src));
    auto clear = make_node(NodeKind::BinaryOp, src);
    clear->punct_id = PunctuatorId::Assign;
    clear->children.push_back(make_arrow_access(frame_ref(frame_decl, src), flag, src));
    clear->children.push_back(make_state_value(0, src));
    auto then = make_block(src);
    then->children.push_back(make_expr_stmt(std::move(clear), src));
    then->children.push_back(std::move(end));
    auto if_alive = make_node(NodeKind::IfStmt, src);
    if_alive->children.push_back(make_arrow_access(frame_ref(frame_decl, src), flag, src));
    if_alive->children.push_back(std::move(then));
    return if_alive;
}

// The flagged members constructed in `n`, in declaration order.
void collect_flagged_members(const Node& n, const std::vector<std::string_view>& flagged,
                             std::vector<std::string_view>& out) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    if (std::string_view m = member_constructed_by(n); !m.empty()) {
        if (std::find(flagged.begin(), flagged.end(), m) != flagged.end())
            out.push_back(m);
        return;
    }
    // An awaiter's store (`build_spilled_protocol`, flagged by
    // `track_awaiter`): constructed after the locals declared before its
    // statement, so a landing cleanup or a `destroy()` in a `try` ends it
    // before them.
    if (n.kind == NodeKind::ExprStmt && n.children.size() == 1 && n.children[0]
        && n.children[0]->is_init_assign && n.children[0]->children.size() == 2) {
        std::string_view m = frame_member_named(n.children[0]->children[0].get());
        if (!m.empty() && std::find(flagged.begin(), flagged.end(), m) != flagged.end())
            out.push_back(m);
        return;
    }
    for (const NodePtr& c : n.children)
        if (c) collect_flagged_members(*c, flagged, out);
}

// Where the resume function's dispatcher jumps for each suspend state in
// the body: the resume label itself, or — for a suspend point inside a
// `try` — a label in front of the outermost `try` around it.
struct ResumeTargets {
    std::unordered_map<int, std::string_view> label;
    // `int __coro_entry = __frame->state;`, the state the resume function
    // was entered with; null when no `try` holds a suspend point.
    NodePtr entry_decl;
    Declaration* entry = nullptr;
    int tries = 0;
};

// `__coro_entry` while `destroy()` leaves the `try` blocks around the
// suspend point it destroys the coroutine at: no state has this value.
constexpr int kEntryDestroying = -6;

// A suspend point inside a `try` body is resumed by entering the `try`
// statement the ordinary way and jumping from the head of its body: no
// `goto` enters a try block from outside ([except.pre]/3), in the source
// language or in the IR. So
//
//     try { S1; __coro_resume_2: …; S2; } catch (…) { … }
//
// becomes
//
//     __coro_try_1: {}
//     try {
//         if (__coro_entry == 2) { __coro_entry = 0; goto __coro_resume_2; }
//         if (__coro_entry == -1002) {          // kStateDestroyAt - 2
//             __coro_entry = 0; <the body's locals end>;
//             __coro_entry = -6; goto __coro_tryexit_1;
//         }
//         S1; __coro_resume_2: …; S2;
//     } catch (…) { … }
//     __coro_tryexit_1: {}
//     if (__coro_entry == -6) { <the enclosing try's locals end, …> }
//
// and the dispatcher jumps to `__coro_try_1` for state 2 and for -1002; a
// `try` nested in this one gets the same treatment, the outer head jumping
// to the inner `try`'s label. The heads test `__coro_entry`, not
// `__frame->state`: an `await_suspend` that answers `false` or throws
// leaves its slot number in the state, and a loop may enter the `try`
// again from its top.
//
// `destroy()` at such a suspend point destroys the locals in scope there
// ([dcl.fct.def.coroutine]/12) INSIDE the `try` blocks around it, one
// block at a time from the innermost out: an exception out of one of
// their destructors is the block's to catch, and compiled code runs on
// from its handler (cps_interp.cpp `__cpplet_coro_destroy` then destroys
// the coroutine where it stops again). The block's exit check is filled in
// by the enclosing routed `try` (its own destroy step) or, outside every
// one, by `process_funcdef` (`state = kStateDestroy; goto __coro_unwind;`,
// the unwind entry for the rest).
//
// An exception that leaves the body destroys the body's own objects
// before a handler is entered ([except.ctor]/1). Its spilled locals live
// in the frame, so the body gets a second child behind it, a Block marked
// `ends_spilled_local` that ends the ones alive in reverse declaration
// order — lowered as a landing-pad cleanup (lower_stmt.cpp `lower_try`).
//
// Appends the suspend states met in `n` to `states`, and the exit checks
// of the routed `try` statements in `n` outside every routed one to
// `open_exits` (their empty `then` blocks).
void route_resumes_into_tries(SymbolTable& st, Node& n, Declaration* frame_decl,
                              Scope* resume_scope,
                              const std::vector<std::string_view>& flagged,
                              ResumeTargets& targets, std::vector<int>& states,
                              std::vector<Node*>& open_exits) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    if (n.kind == NodeKind::LabelStmt) {
        constexpr std::string_view prefix = "__coro_resume_";
        if (n.text.substr(0, prefix.size()) == prefix) {
            int k = 0;
            for (char ch : n.text.substr(prefix.size())) k = k * 10 + (ch - '0');
            states.push_back(k);
            targets.label[k] = n.text;
        }
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (!n.children[i]) continue;
        Node& c = *n.children[i];
        Node* body = try_body(c);
        if (!body) {
            route_resumes_into_tries(st, c, frame_decl, resume_scope, flagged,
                                     targets, states, open_exits);
            continue;
        }
        std::vector<int> inside;
        std::vector<Node*> inner_exits;
        route_resumes_into_tries(st, *body, frame_decl, resume_scope, flagged,
                                 targets, inside, inner_exits);
        // An exception that leaves the body or a handler destroys the
        // objects it constructed first ([except.ctor]/1, the comment
        // above), whether or not a suspend point lies in it: a `co_return`
        // alone is reason enough to spill its locals. A handler has no
        // handler of its own to stand the landing cleanup next to, so its
        // compound statement becomes `{ try <it> <cleanup> }`, a `try`
        // with no handler: the exception goes on once its locals end.
        auto landing_cleanup = [&](const std::vector<std::string_view>& ms) {
            auto ends = make_block(c);
            ends->ends_spilled_local = true;
            for (auto m = ms.rbegin(); m != ms.rend(); ++m)
                ends->children.push_back(end_if_alive(st, frame_decl, *m, c));
            return ends;
        };
        for (NodePtr* hb : handler_bodies(c)) {
            std::vector<int> none;
            std::vector<Node*> no_exits;
            route_resumes_into_tries(st, **hb, frame_decl, resume_scope, flagged,
                                     targets, none, no_exits);
            std::vector<std::string_view> hm;
            collect_flagged_members(**hb, flagged, hm);
            if (hm.empty()) continue;
            auto guarded = make_node(NodeKind::TryStmt, **hb);
            auto wrap = make_block(**hb);
            guarded->children.push_back(std::move(*hb));
            guarded->children.push_back(landing_cleanup(hm));
            wrap->children.push_back(std::move(guarded));
            *hb = std::move(wrap);
        }
        std::vector<std::string_view> members;
        collect_flagged_members(*body, flagged, members);
        if (inside.empty()) {
            if (!members.empty())
                c.children.insert(c.children.begin() + 1, landing_cleanup(members));
            continue;
        }
        if (!targets.entry) {
            auto int_t = make_node(NodeKind::BuiltinType, c);
            int_t->keyword_id = KeywordId::Int;
            std::string_view name = st.intern("__coro_entry");
            targets.entry_decl = make_var_decl(
                std::move(int_t), name,
                make_arrow_access(frame_ref(frame_decl, c), "state", c), c);
            targets.entry = register_local(st, resume_scope, name, *targets.entry_decl);
        }
        auto entry_ref = [&]() {
            auto r = make_name_ref(targets.entry->name, c);
            r->resolved_decl = targets.entry;
            return r;
        };
        auto set_entry = [&](int v) {
            auto assign = make_node(NodeKind::BinaryOp, c);
            assign->punct_id = PunctuatorId::Assign;
            assign->children.push_back(entry_ref());
            assign->children.push_back(make_state_value(v, c));
            return make_expr_stmt(std::move(assign), c);
        };
        auto entry_is = [&](int v) {
            auto cmp = make_node(NodeKind::BinaryOp, c);
            cmp->punct_id = PunctuatorId::Equal;
            cmp->children.push_back(entry_ref());
            cmp->children.push_back(make_state_value(v, c));
            return cmp;
        };
        const int n_try = ++targets.tries;
        std::string_view label = st.intern("__coro_try_" + std::to_string(n_try));
        std::string_view exit_label = st.intern("__coro_tryexit_" + std::to_string(n_try));
        // This body's step of a `destroy()`: its alive locals end, in
        // reverse order, inside it; the entry reads 0 meanwhile, so a
        // handler that catches an exception of theirs runs on as usual.
        auto destroy_step = [&](Node& blk) {
            blk.children.push_back(set_entry(0));
            for (auto m = members.rbegin(); m != members.rend(); ++m)
                blk.children.push_back(end_if_alive(st, frame_decl, *m, c));
            blk.children.push_back(set_entry(kEntryDestroying));
            blk.children.push_back(make_goto_stmt(exit_label, c));
        };
        std::vector<NodePtr> head;
        for (int k : inside) {
            std::string_view target = targets.label[k];
            const bool nested = target.substr(0, 11) == "__coro_try_";
            auto then = make_block(c);
            // An inner `try`'s head still has to read the state.
            if (!nested) then->children.push_back(set_entry(0));
            then->children.push_back(make_goto_stmt(target, c));
            auto jump = make_node(NodeKind::IfStmt, c);
            jump->children.push_back(entry_is(k));
            jump->children.push_back(std::move(then));
            head.push_back(std::move(jump));
            auto dthen = make_block(c);
            if (nested) dthen->children.push_back(make_goto_stmt(target, c));
            else destroy_step(*dthen);
            auto djump = make_node(NodeKind::IfStmt, c);
            djump->children.push_back(entry_is(static_cast<int>(
                coroutine_frame::kStateDestroyAt - k)));
            djump->children.push_back(std::move(dthen));
            head.push_back(std::move(djump));
        }
        for (Node* e : inner_exits) destroy_step(*e);
        for (std::size_t j = 0; j < head.size(); ++j)
            body->children.insert(body->children.begin() + static_cast<std::ptrdiff_t>(j),
                                  std::move(head[j]));
        if (!members.empty())
            c.children.insert(c.children.begin() + 1, landing_cleanup(members));
        for (int k : inside) {
            targets.label[k] = label;
            states.push_back(k);
        }
        NodePtr mark = make_label_stmt(label, nullptr, c);
        NodePtr exit_mark = make_label_stmt(exit_label, nullptr, c);
        auto exit_then = make_block(c);
        open_exits.push_back(exit_then.get());
        auto exit_check = make_node(NodeKind::IfStmt, c);
        exit_check->children.push_back(entry_is(kEntryDestroying));
        exit_check->children.push_back(std::move(exit_then));
        if (n.kind == NodeKind::Block) {
            n.children.insert(n.children.begin() + static_cast<std::ptrdiff_t>(i),
                              std::move(mark));
            n.children.insert(n.children.begin() + static_cast<std::ptrdiff_t>(i + 2),
                              std::move(exit_mark));
            n.children.insert(n.children.begin() + static_cast<std::ptrdiff_t>(i + 3),
                              std::move(exit_check));
            i += 3;
        } else {
            auto block = make_block(c);
            block->children.push_back(std::move(mark));
            block->children.push_back(std::move(n.children[i]));
            block->children.push_back(std::move(exit_mark));
            block->children.push_back(std::move(exit_check));
            n.children[i] = std::move(block);
        }
    }
}

// Walk `node` collecting every VarDecl AST node. The post-flatten
// resume function's body holds these, but their Declarations were
// registered by scope-builder in the ORIGINAL function's scope
// hierarchy — `lower_var_decl`'s `current_scope_->find_direct`
// won't see them once the body has been moved to the resume scope.
// `expose_user_locals` registers a mirror entry in `resume_scope`
// for each so the lookup succeeds and `var_map_[d] = ir_var` fires.
void collect_var_decls(Node& n, std::vector<Node*>& out) {
    switch (n.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
            return;
        default:
            break;
    }
    // A structured binding's names are Declarations whose `ast_node` is
    // the StructuredBindingDecl (#2624).
    if (n.kind == NodeKind::VarDecl || n.kind == NodeKind::StructuredBindingDecl)
        out.push_back(&n);
    for (auto& c : n.children) {
        if (c) collect_var_decls(*c, out);
    }
}

void expose_user_locals(SymbolTable& /*st*/, Node& user_body,
                          Scope* func_scope_orig, Scope* resume_scope) {
    if (!func_scope_orig || !resume_scope) return;
    std::vector<Node*> var_decls;
    collect_var_decls(user_body, var_decls);
    // Walk every scope reachable from the original function's scope
    // (the function scope itself plus every descendant Block / for /
    // etc. scope) and look for a Declaration whose ast_node matches
    // any of the user-body VarDecls. Add a mirror entry to
    // resume_scope so post-flatten lookup finds the same Declaration.
    std::vector<Scope*> stack = {func_scope_orig};
    while (!stack.empty()) {
        Scope* s = stack.back();
        stack.pop_back();
        for (Scope* c : s->children) stack.push_back(c);
        for (auto& kv : s->by_name) {
            for (Declaration* d : kv.second) {
                if (!d || !d->ast_node) continue;
                for (Node* vd : var_decls) {
                    if (d->ast_node != vd) continue;
                    auto& bucket = resume_scope->by_name[d->name];
                    bool already = false;
                    for (Declaration* e : bucket) if (e == d) {
                        already = true;
                        break;
                    }
                    if (!already) bucket.push_back(d);
                }
            }
        }
    }
}

// Walk `node` in place; whenever a NameRef's `resolved_decl` is
// one of the ramp params, replace it with `__frame->arg_<name>`.
// The frame field name mirrors the synth'd field added by
// `build_frame_class`. Stops at nested function-shaped boundaries.
void rewrite_param_refs(SymbolTable& st, Node& node,
                          const std::vector<Declaration*>& ramp_params,
                          Declaration* frame_param) {
    switch (node.kind) {
        case NodeKind::LambdaExpr:
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
            return;
        default:
            break;
    }
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (!node.children[i]) continue;
        Node& c = *node.children[i];
        if (c.kind == NodeKind::NameRef && c.resolved_decl) {
            for (Declaration* p : ramp_params) {
                if (c.resolved_decl == p) {
                    std::string fld_raw = "arg_" + std::string(p->name);
                    std::string_view fld = st.intern(fld_raw);
                    auto access = make_arrow_access(
                        frame_ref(frame_param, c), fld, c);
                    node.children[i] = std::move(access);
                    break;
                }
            }
            continue;
        }
        rewrite_param_refs(st, c, ramp_params, frame_param);
    }
}

// #2096 — the frame member a variable of the coroutine lives in once the
// body is rewritten: a spilled local's `__frame->__local_x_N`, a
// parameter's `__frame->arg_x`; null for any other declaration.
NodePtr frame_member_of(SymbolTable& st, const Declaration* d,
                        const std::vector<SpilledLocal>& spilled,
                        const std::vector<Declaration*>& ramp_params,
                        Declaration* frame_param, const Node& src) {
    if (!d) return nullptr;
    for (const SpilledLocal& s : spilled)
        if (s.decl == d)
            return make_arrow_access(frame_ref(frame_param, src), s.field_name, src);
    for (const Declaration* p : ramp_params)
        if (p == d)
            return make_arrow_access(frame_ref(frame_param, src),
                                     st.intern("arg_" + std::string(p->name)), src);
    return nullptr;
}

// The variable a simple capture `x` / `&x` names: ordinary unqualified
// lookup from the scope the lambda is written in
// ([expr.prim.lambda.capture]/2 — the entity the identifier finds), up to
// the coroutine's own function scope, which holds its parameters. A name
// declared after the lambda is not in scope there ([basic.scope.pdecl]/1).
const Declaration* captured_variable(SymbolTable& st, const Node& lambda,
                                     const Node& name) {
    Scope* inner = st.scope_for(&lambda);
    for (Scope* s = inner ? inner->parent : nullptr; s; s = s->parent) {
        if (const auto* ds = s->find_direct(name.text)) {
            for (const Declaration* d : *ds) {
                if (d->kind != DeclKind::Variable) return nullptr;
                if (name.tu_order && d->ast_node
                    && d->ast_node->tu_order > name.tu_order)
                    continue;
                // #3198 — a header declaration of a flattened `if` /
                // `switch` / `for` (`if (auto [a, b] = p; a)`) is also
                // filed in the enclosing scope for the lowering's lookup
                // (`expose_in_enclosing_scope`), but its scope ends with
                // its statement: a lambda after the statement does not
                // see it.
                if (d->owning_scope && d->owning_scope != s) continue;
                return d;
            }
        }
        if (s->kind == ScopeKind::Function) break;
    }
    return nullptr;
}

// #2096 — a lambda in the body captures by name, and the IR builds its
// closure from the capture list by looking the name up where the lambda
// is (lower_expr.cpp, the LambdaExpr `Construct`): for a spilled local
// that finds the resume function's stand-in of the declaration (a copy
// that dies at the next suspend), for a parameter nothing at all. But the
// variable the capture names IS its frame member, so each simple capture
// of one gets the member as its initializer — `[&i]` becomes
// `[&i = __frame->__local_i_0]`, `[p]` becomes `[p = __frame->arg_p]` —
// which binds the reference field to the member / copies the member into
// the field exactly as the capture of the variable would. An
// init-capture's initializer is evaluated where the lambda is
// ([expr.prim.lambda.capture]/6), so its uses are routed through the
// frame like any other. The lambda's body is its closure's `operator()`,
// lowered elsewhere: left alone. Runs after the local and parameter
// rewrites, which stop at a LambdaExpr.
void route_lambda_captures(SymbolTable& st, Node& node,
                           const std::vector<SpilledLocal>& spilled,
                           const std::vector<Declaration*>& ramp_params,
                           Declaration* frame_param) {
    switch (node.kind) {
        case NodeKind::FuncDef: case NodeKind::CtorDef: case NodeKind::DtorDef:
        case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    if (node.kind != NodeKind::LambdaExpr) {
        for (NodePtr& c : node.children)
            if (c) route_lambda_captures(st, *c, spilled, ramp_params, frame_param);
        return;
    }
    if (node.children.empty() || !node.children[0]
        || node.children[0]->kind != NodeKind::CaptureList)
        return;
    for (NodePtr& cp : node.children[0]->children) {
        if (!cp || cp->kind != NodeKind::Capture || cp->children.empty()) continue;
        Node& cap = *cp;
        if (cap.keyword_id == KeywordId::This || cap.punct_id == PunctuatorId::Ellipsis)
            continue;
        if (cap.children.size() >= 2) {
            for (std::size_t i = 1; i < cap.children.size(); ++i) {
                NodePtr& init = cap.children[i];
                if (!init) continue;
                if (init->kind == NodeKind::NameRef) {
                    if (NodePtr m = frame_member_of(st, init->resolved_decl, spilled,
                                                    ramp_params, frame_param, *init))
                        init = std::move(m);
                    continue;
                }
                rewrite_local_refs(*init, spilled, frame_param);
                rewrite_param_refs(st, *init, ramp_params, frame_param);
            }
            continue;
        }
        const Node& nm = *cap.children[0];
        if (nm.kind != NodeKind::NameRef || !cap.text.empty()) continue;
        if (NodePtr m = frame_member_of(st, captured_variable(st, node, nm), spilled,
                                        ramp_params, frame_param, nm))
            cap.children.push_back(std::move(m));
    }
}

// #738 — a call through a class object the coroutine owns: `f(i)` with
// `F f` a parameter, or `t(4)` with `t` a local, is pinned by the
// resolver ON ITS NAME to the class's `operator()` ([over.call.object]),
// so the name no longer says which variable it is — the lowering finds
// it by name lookup at the call (lower_call.cpp
// `find_unqualified_receiver`). In the resume function that variable is
// a frame member: the name is either not declared there (a parameter:
// the call lost its object) or declares the unconstructed stand-in
// `expose_user_locals` gives a local. So before the body moves, each
// such call is spelled the way `f.operator()(i)` resolves —
// `(MemberAccess . (NameRef f -> f) (NameRef operator() -> op))` — by
// the same lookup the lowering does, run at the call's scope; the
// parameter / local rewrites then turn `f` into its frame member like
// any other use. Only a variable of this function (its parameters and
// block-scope locals) is touched.
void spell_object_calls_as_member_calls(SymbolTable& st, Node& n, Scope* scope,
                                        const Scope* func_scope) {
    switch (n.kind) {
        case NodeKind::LambdaExpr: case NodeKind::FuncDef: case NodeKind::CtorDef:
        case NodeKind::DtorDef: case NodeKind::ClassDecl:
            return;
        default:
            break;
    }
    if (Scope* own = st.scope_for(&n)) scope = own;
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::NameRef && scope) {
        Node& callee = *n.children[0];
        const Declaration* op = callee.resolved_decl;
        // `operator()`, or an instance of a member template of it
        // (`operator()<int>`, a generic lambda's) — only a member
        // function can have that name.
        std::string_view op_name = op ? std::string_view(op->name) : std::string_view{};
        if (const auto colons = op_name.rfind("::"); colons != std::string_view::npos)
            op_name = op_name.substr(colons + 2);
        if (op && op->kind == DeclKind::Function
            && op_name.substr(0, 10) == "operator()") {
            LookupRequest req;
            req.path = {callee.text};
            req.from_scope = scope;
            req.kind = LookupKind::Ordinary;
            req.tu = callee.tu_index;
            const LookupResult res = lookup_visible_at(st, req, callee.tu_order);
            const Declaration* var = nullptr;
            for (const Declaration* d : res.candidates)
                if (d && d->kind == DeclKind::Variable) { var = d; break; }
            bool own = false;
            for (const Scope* s = var ? var->owning_scope : nullptr; s; s = s->parent) {
                if (s == func_scope) { own = true; break; }
                if (s->kind != ScopeKind::Block) break;
            }
            if (own) {
                NodePtr object = std::move(n.children[0]);
                object->resolved_decl = var;
                auto member = make_name_ref("operator()", *object);
                member->resolved_decl = op;
                auto access = make_node(NodeKind::MemberAccess, *object);
                access->punct_id = PunctuatorId::Dot;
                access->children.push_back(std::move(object));
                access->children.push_back(std::move(member));
                n.children[0] = std::move(access);
            }
        }
    }
    for (auto& c : n.children)
        if (c) spell_object_calls_as_member_calls(st, *c, scope, func_scope);
}

// Is `name` `std::coroutine_traits<…>::promise_type` as
// `traits_promise_name` spells it, its template not resolved?
bool is_unpinned_traits_name(const Node& name) {
    const Node* tid = name.children.empty() ? nullptr : name.children[0].get();
    if (!tid || tid->kind != NodeKind::TemplateId || tid->children.empty()) return false;
    const Node* head = tid->children[0].get();
    return head && head->kind == NodeKind::QualifiedName && head->children.size() == 2
           && head->children[0] && head->children[0]->text == "std" && head->children[1]
           && head->children[1]->text == "coroutine_traits" && !head->children[1]->resolved_decl;
}

// Pin the template such a name names; false when there is none.
bool pin_traits_template(SymbolTable& st, Node& name) {
    Declaration* tmpl = nullptr;
    if (const auto* ns = st.root().find_direct("std"))
        for (const Declaration* d : *ns)
            if (d && d->introduced_scope && !tmpl)
                if (const auto* hits = d->introduced_scope->find_direct("coroutine_traits"))
                    for (Declaration* h : *hits)
                        if (h && h->is_template) tmpl = h;
    if (!tmpl) return false;
    Node& head = *name.children[0]->children[0];
    head.resolved_decl = tmpl;
    head.children.back()->resolved_decl = tmpl;
    return true;
}

// Resolve the promise class's Declaration from the function's
// promise_type_node (a QualifiedName(R, promise_type)). Used to
// look up promise methods' return types for awaiter spilling.
const Declaration* resolve_promise_class(SymbolTable& st,
                                            Scope* search_scope,
                                            const Node& promise_type_node) {
    if (promise_type_node.kind != NodeKind::QualifiedName) return nullptr;
    if (promise_type_node.children.size() < 2) return nullptr;
    // #3287 — the trait's name as `synth_coroutine_frames` built it, before
    // there were scopes, names no declaration, and the class of a
    // template-id is found through the template it names.
    if (is_unpinned_traits_name(promise_type_node)) {
        NodePtr pinned = deep_copy(promise_type_node);
        return pin_traits_template(st, *pinned)
                   ? resolve_promise_class(st, search_scope, *pinned) : nullptr;
    }
    const Node& head = *promise_type_node.children[0];
    const Node& tail = *promise_type_node.children[1];
    if (tail.kind != NodeKind::NameRef) return nullptr;
    // A `promise_type` that is an alias (`using promise_type =
    // detail::Promise<T>;`) names the class its target denotes
    // ([dcl.typedef]/2) — in an instance, the substituted target, from
    // the scope the alias was declared in (bounded, like every alias peel).
    auto through_alias = [&](const Declaration* h) -> const Declaration* {
        for (int hop = 0; hop < 8 && h && h->kind == DeclKind::Type && !h->introduced_scope
                          && h->ast_node;
             ++hop) {
            const Node* target = ast_helpers::alias_target_of(*h->ast_node);
            if (!target) return nullptr;
            h = class_decl_for_type(*target, st, h->owning_scope, st.instance_registry());
        }
        return h && h->kind == DeclKind::Type && h->introduced_scope ? h : nullptr;
    };
    // #397 — a class-template return type (`Gen<int>::promise_type`): the
    // promise is the nested class of the INSTANCE `Gen<int>`, whose member
    // functions carry the substituted signatures (`suspend_always
    // yield_value(int)`, not `(T)`). The primary template's own
    // `promise_type` would hand the awaiter fields a dependent type, and
    // a null answer leaves the coroutine on the three-evaluation protocol
    // (`final_suspend()` called twice, a `coroutine_handle<promise_type>`
    // parameter given the raw frame).
    // A qualified head (`ns::Task<int>`, `ns::Plain`) is resolved the same
    // way, by the class it names.
    if (head.kind != NodeKind::NameRef) {
        const Declaration* d = class_decl_for_type(
            promise_type_node, st, search_scope, st.instance_registry());
        if (d && d->kind == DeclKind::Type && d->introduced_scope) return d;
        const Declaration* r = class_decl_for_type(
            head, st, search_scope, st.instance_registry());
        if (!r || !r->introduced_scope) return nullptr;
        if (auto* hits = r->introduced_scope->find_direct(tail.text)) {
            for (const Declaration* h : *hits)
                if (const Declaration* c = through_alias(h)) return c;
        }
        return nullptr;
    }
    // Walk up to find the return type's class.
    const Declaration* r_decl = nullptr;
    for (Scope* s = search_scope; s; s = s->parent) {
        if (auto* hits = s->find_direct(head.text)) {
            for (Declaration* d : *hits) {
                if (d && d->kind == DeclKind::Type) {
                    r_decl = d;
                    break;
                }
            }
            if (r_decl) break;
        }
    }
    // A return type spelled through an alias (`using TI = Task<int>;
    // TI c()`) is the class the alias names (#3157).
    if (r_decl && !r_decl->introduced_scope) r_decl = through_alias(r_decl);
    if (!r_decl || !r_decl->introduced_scope) return nullptr;
    // Find `promise_type` inside R's scope.
    if (auto* hits = r_decl->introduced_scope->find_direct(tail.text)) {
        for (const Declaration* d : *hits) {
            if (d && d->kind == DeclKind::Type)
                return d->introduced_scope ? d : through_alias(d);
        }
    }
    return nullptr;
}

// Look up the return-type AST node of a promise class's method
// named `name`: the awaiter type the spilled protocol gives its frame
// field. Returns nullptr if there's no such method, or overloads whose
// declared return types are not all the same type (`yield_value(const
// T&)` and `yield_value(T&&)` both returning `suspend_always` share the
// field, whichever overload the call selects) — the caller then falls
// back to the three-evaluation protocol.
const Node* promise_method_return_type(SymbolTable& st, const Declaration* promise_cls,
                                          std::string_view name) {
    if (!promise_cls || !promise_cls->introduced_scope) return nullptr;
    const std::vector<const Declaration*> hits = class_member_decls(st, promise_cls, name);
    auto declared_return = [](const Declaration* d) -> const Node* {
        if (!d->ast_node) return nullptr;
        const Node& fn = *d->ast_node;
        if (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) return nullptr;
        if (fn.children.empty()) return nullptr;
        return fn.children[0].get();
    };
    const Node* rt = nullptr;
    bool any = false;
    for (const Declaration* d : hits) {
        if (!d || d->kind != DeclKind::Function) continue;
        const Node* r = declared_return(d);
        if (!r) return nullptr;
        if (!any) {
            rt = r;
            any = true;
            continue;
        }
        // A second overload: the field type is decided only when every
        // overload declares the same type ([expr.yield]/1 awaits the
        // result of whichever one overload resolution selects).
        const target::TargetInfo* ti = promise_cls->introduced_scope->target_info;
        if (!ti || !types_equal_with_identity(*rt, *r, *ti)) return nullptr;
    }
    return rt;
}

// Find the frame ClassBody (so we can extend it with awaiter fields).
// The frame class lives in the same parent scope as the FuncDef;
// build_frame_class named it `__CoroFrame_<fn>`.
Node* frame_classbody(Scope* parent_scope, std::string_view class_name) {
    if (!parent_scope) return nullptr;
    const auto* hits = parent_scope->find_direct(class_name);
    if (!hits) return nullptr;
    for (const Declaration* d : *hits) {
        if (!d || d->kind != DeclKind::Type) continue;
        if (!d->ast_node || d->ast_node->kind != NodeKind::ClassDecl) continue;
        Node& cls = const_cast<Node&>(*d->ast_node);
        for (auto& c : cls.children) {
            if (c && c->kind == NodeKind::ClassBody) return c.get();
        }
    }
    return nullptr;
}

// The frame class's own scope (see `frame_classbody`).
Scope* frame_class_scope(Scope* parent_scope, std::string_view class_name) {
    if (!parent_scope) return nullptr;
    const auto* hits = parent_scope->find_direct(class_name);
    if (!hits) return nullptr;
    for (const Declaration* d : *hits) {
        if (!d || d->kind != DeclKind::Type) continue;
        if (!d->ast_node || d->ast_node->kind != NodeKind::ClassDecl) continue;
        return d->introduced_scope;
    }
    return nullptr;
}

// The key both synth passes mangle the frame-class and resume-fn
// names from: `<fn>` for a free function, `<Owner>_<fn>` for a member.
// `synth_coroutine_frames` (pre-scope) and `process_funcdef` (post-
// resolve) derive it independently and MUST agree — the second finds
// what the first spliced purely by name.
//
// #738 — a function-template INSTANCE is named by its registry key
// (`tg<int>`, `tg<const char*>`), which is no identifier: such a name is
// spelled with every character outside [A-Za-z0-9] as `_` and two hex
// digits (`tg_3cint_3e`). One-to-one, so two instances never share a
// frame class; a plain name stays as written.
std::string coro_synth_key(std::string_view owner_class,
                             std::string_view fn_name) {
    std::string fn;
    const bool plain = std::all_of(fn_name.begin(), fn_name.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    });
    if (plain) {
        fn = std::string(fn_name);
    } else {
        static const char hex[] = "0123456789abcdef";
        for (char c : fn_name) {
            const auto u = static_cast<unsigned char>(c);
            if (std::isalnum(u)) { fn += c; continue; }
            fn += '_';
            fn += hex[u >> 4];
            fn += hex[u & 15];
        }
    }
    if (owner_class.empty()) return fn;
    // #1305 — a class-template INSTANCE owner is spelled `TT<int>`: the
    // same escape keeps the key an identifier (a plain class name is
    // unchanged by it).
    return coro_synth_key({}, owner_class) + "_" + fn;
}

// The name a coroutine FuncDef's frame class and resume function are
// keyed on: its NameRef's text, or `operator()` for a call operator — a
// coroutine lambda's closure (#738). Empty for any other name (an
// out-of-line `A::f`, another operator): such a coroutine is not lowered.
// A static member function — or the instance of a static member function
// TEMPLATE (#1419), whose Declaration the instantiator does not stamp
// `static`: the primary's is (ir/lower_collect.cpp reads it the same way).
bool static_member_fn(const Declaration& d) {
    return d.is_static_member
           || (d.specialization_of && d.specialization_of->is_static_member);
}

std::string_view coroutine_name_of(const Node& fd) {
    if (fd.children.size() < 2 || !fd.children[1]) return {};
    const Node& name = *fd.children[1];
    if (name.kind == NodeKind::NameRef) return name.text;
    if (name.kind == NodeKind::OperatorName
        && simple_operator_name_text(name) == "operator()")
        return "operator()";
    return {};
}

// The enclosing class name for a member function's scope, empty for a
// free function. `func_scope->parent` is the class scope for a member.
std::string_view owner_class_of(const Scope* func_scope) {
    const Scope* p = func_scope ? func_scope->parent : nullptr;
    if (!p || p->kind != ScopeKind::Class || !p->owning_decl) return {};
    return p->owning_decl->name;
}

// Add an `<awaiter_type> <field_name>;` VarDecl to the frame
// class's ClassBody. Returns true on success. The field's name is
// stored interned so the synth NameRef's string_view stays valid.
bool add_awaiter_field(SymbolTable& st, Node* body, const Node* awaiter_type,
                         std::string_view field_name, const Node& src) {
    if (!body || !awaiter_type) return false;
    auto vd = std::make_unique<Node>();
    vd->kind = NodeKind::VarDecl;
    vd->start_loc = src.start_loc;
    vd->end_loc = src.end_loc;
    vd->children.push_back(deep_copy(*awaiter_type));
    auto nm = std::make_unique<Node>();
    nm->kind = NodeKind::NameRef;
    nm->text = st.intern(field_name);
    nm->start_loc = src.start_loc;
    nm->end_loc = src.end_loc;
    vd->children.push_back(std::move(nm));
    body->children.push_back(std::move(vd));
    return true;
}

// Look up the synth'd resume function declaration in `parent_scope`.
// The synth pass produced `void __<fn>_resume(__CoroFrame_<fn>*)`
// right before the FuncDef; scope-builder registered both.
Declaration* find_resume_decl(Scope* parent_scope,
                                std::string_view resume_name) {
    if (!parent_scope) return nullptr;
    const auto* hits = parent_scope->find_direct(resume_name);
    if (!hits) return nullptr;
    for (Declaration* d : *hits) {
        if (d && d->kind == DeclKind::Function && d->ast_node) {
            return d;
        }
    }
    return nullptr;
}

// Look up the `__frame` parameter in the resume function's scope.
Declaration* find_frame_param(Scope* resume_scope) {
    if (!resume_scope) return nullptr;
    const auto* hits = resume_scope->find_direct("__frame");
    if (!hits || hits->empty()) return nullptr;
    return hits->front();
}

// Build the rewritten body for the resume function with full
// state-machine dispatch:
//
//   // dispatcher
//   if (__frame->state == 1) goto __coro_resume_1;
//   if (__frame->state == 2) goto __coro_resume_2;
//   ...
//   if (__frame->state == M) goto __coro_resume_M;
//   // (state == 0 falls through to initial_suspend's pre-check)
//
//   // initial_suspend (state initial_state):
//   if (!__frame->promise.initial_suspend().await_ready()) {
//       __frame->state = initial_state;
//       __frame->promise.initial_suspend().await_suspend();
//       return;
//   }
//   __coro_resume_<initial_state>: {}
//   __frame->promise.initial_suspend().await_resume();
//
//   // user body (children spliced in; each `co_await E;` produces
//   //  another 3-stmt protocol with a fresh state K)
//   ...
//
// __coro_final:
//   __frame->state = -1;
//   if (!__frame->promise.final_suspend().await_ready()) {
//       __frame->state = final_state;
//       __frame->promise.final_suspend().await_suspend();
//       return;
//   }
//   __coro_resume_<final_state>: {}
//   __frame->promise.final_suspend().await_resume();
//
// The user body's children are spliced flat into the outer block —
// suspend-point labels must live at the same Block level as the
// dispatcher's gotos (cpplet's `Goto` searches the current block's
// direct children only and then propagates UP; it never descends
// into nested blocks to find a label). Suspends inside nested
// blocks (`if (cond) co_yield x;`) work for the run-through
// direction but won't re-enter cleanly via `handle.resume()` —
// documented limitation, lifted when Tier 3 spilling lands.
NodePtr build_resume_body(SymbolTable& st, const Node& src,
                            Declaration* frame_param,
                            NodePtr user_body,
                            std::string_view final_label,
                            int initial_state, int final_state,
                            int max_state,
                            std::string_view init_spill_field,
                            std::string_view final_spill_field,
                            const std::vector<std::string_view>& unwind_fields,
                            const std::vector<std::string_view>& param_fields,
                            ResumeTargets& resume_targets,
                            const AwaitSuspend& init_kind,
                            const AwaitSuspend& final_kind,
                            const Node* init_operator_operand,
                            const Node* final_operator_operand,
                            const Scope* operator_scope,
                            NodePtr init_raise, NodePtr final_raise) {
    auto out = make_block(src);
    // The awaiter's end, after its `await_resume` (`process_funcdef`).
    auto end_awaiter = [&](std::vector<NodePtr>& protocol, std::string_view field,
                           NodePtr raise) {
        if (!raise || protocol.empty()) return;
        protocol.insert(protocol.begin() + 1, std::move(raise));
        protocol.push_back(end_if_alive(st, frame_param, field, src));
    };
    // #2993 — a selected `operator co_await` applied to the initial /
    // final awaitable (`process_funcdef` found it from the method's
    // declared return type).
    auto with_operator = [&](NodePtr call, const Node* operand) {
        if (!operand) return call;
        NodePtr t = deep_copy(*operand);
        return apply_operator_co_await(st, std::move(call), t, src, operator_scope);
    };

    // `{ __frame->state = kStateDestroyed; <promise ends>; <parameter copies
    // end, in reverse order>; <the storage goes>; }` —
    // the objects of the coroutine state itself ([dcl.fct.def.coroutine]
    // /13: the copies' lifetime ends right after the promise's), which
    // end when the state is destroyed: by `destroy()` (#2688) and when
    // control flows off the end of the coroutine (#2992, /11).
    // One statement: an exception out of one destructor leaves the others
    // to run under it (#3212); the state tells the caller that these were
    // reached. The storage goes here and not in the caller: a coroutine may
    // be destroyed while its own `await_suspend` runs.
    auto state_objects_end = [&]() {
        auto blk = make_block(src);
        auto destroyed = make_node(NodeKind::BinaryOp, src);
        destroyed->punct_id = PunctuatorId::Assign;
        destroyed->children.push_back(
            make_arrow_access(frame_ref(frame_param, src), "state", src));
        destroyed->children.push_back(make_state_value(
            static_cast<int>(coroutine_frame::kStateDestroyed), src));
        blk->children.push_back(make_expr_stmt(std::move(destroyed), src));
        auto end = make_node(NodeKind::ExprStmt, src);
        end->ends_spilled_local = true;
        auto end_member = [&](std::string_view member) {
            end->children.push_back(
                make_arrow_access(frame_ref(frame_param, src), member, src));
        };
        end_member("promise");
        for (auto it = param_fields.rbegin(); it != param_fields.rend(); ++it)
            end_member(*it);
        blk->children.push_back(std::move(end));
        auto release = make_node(NodeKind::DeleteExpr, src);
        release->ends_spilled_local = true;
        release->children.push_back(frame_ref(frame_param, src));
        blk->children.push_back(make_expr_stmt(std::move(release), src));
        return blk;
    };

    // `if (__frame->state == -1) return;` — resuming a coroutine
    // suspended at its final suspend point is UB ([expr.await]/4);
    // make it a harmless no-op instead of falling through the
    // dispatcher into a re-run of the body. #273.
    {
        auto cmp = make_node(NodeKind::BinaryOp, src);
        cmp->punct_id = PunctuatorId::Equal;
        cmp->children.push_back(
            make_arrow_access(frame_ref(frame_param, src), "state", src));
        cmp->children.push_back(make_state_value(-1, src));
        auto if_stmt = make_node(NodeKind::IfStmt, src);
        if_stmt->children.push_back(std::move(cmp));
        if_stmt->children.push_back(make_return_stmt(nullptr, src));
        out->children.push_back(std::move(if_stmt));
    }

    // The state the function was entered with, for the heads of the `try`
    // blocks around suspend points (`route_resumes_into_tries`); then
    // `destroy()` at a suspend point K inside one, entered with
    // `kStateDestroyAt - K`, goes into the `try` like a resumption, and at
    // any other one it is the unwind entry's `kStateDestroy`:
    //   if (__frame->state == -1000 - K) goto __coro_try_J;   (each K)
    //   if (__frame->state <= -1000) __frame->state = -3;
    //   __coro_unwind: {}   (the exit of the last routed `try`)
    if (resume_targets.entry_decl)
        out->children.push_back(std::move(resume_targets.entry_decl));
    {
        auto state_ref = [&]() {
            return make_arrow_access(frame_ref(frame_param, src), "state", src);
        };
        for (int k = 1; k <= max_state; ++k) {
            auto t = resume_targets.label.find(k);
            if (t == resume_targets.label.end()
                || t->second.substr(0, 11) != "__coro_try_")
                continue;
            auto cmp = make_node(NodeKind::BinaryOp, src);
            cmp->punct_id = PunctuatorId::Equal;
            cmp->children.push_back(state_ref());
            cmp->children.push_back(make_state_value(
                static_cast<int>(coroutine_frame::kStateDestroyAt - k), src));
            auto if_stmt = make_node(NodeKind::IfStmt, src);
            if_stmt->children.push_back(std::move(cmp));
            if_stmt->children.push_back(make_goto_stmt(t->second, src));
            out->children.push_back(std::move(if_stmt));
        }
        auto cmp = make_node(NodeKind::BinaryOp, src);
        cmp->punct_id = PunctuatorId::LessEqual;
        cmp->children.push_back(state_ref());
        cmp->children.push_back(make_state_value(
            static_cast<int>(coroutine_frame::kStateDestroyAt), src));
        auto assign = make_node(NodeKind::BinaryOp, src);
        assign->punct_id = PunctuatorId::Assign;
        assign->children.push_back(state_ref());
        assign->children.push_back(make_state_value(
            static_cast<int>(coroutine_frame::kStateDestroy), src));
        auto if_stmt = make_node(NodeKind::IfStmt, src);
        if_stmt->children.push_back(std::move(cmp));
        if_stmt->children.push_back(make_expr_stmt(std::move(assign), src));
        out->children.push_back(std::move(if_stmt));
        if (resume_targets.entry)
            out->children.push_back(make_label_stmt(st.intern("__coro_unwind"), nullptr, src));
    }

    // #2613 — the unwind entry: `if (__frame->state == -2 ||
    // __frame->state == -3) { if (__frame->__alive_m) { <m ends>; } …
    // if (__frame->state == -3) { <promise ends>; <parameter copies
    // end>; } return; }`, the flagged locals (`add_liveness_flags`) in
    // reverse declaration order. The interpreter enters it with -2 for an
    // exception escaping the body, ahead of `unhandled_exception()`
    // (cps_interp.cpp `__cpplet_coro_resume`), and with -3 for
    // `coroutine_handle::destroy()` (`__cpplet_coro_destroy`), which
    // destroys the whole coroutine state: then the promise and the
    // parameter copies, in reverse order, end after the locals (#2688,
    // [dcl.fct.def.coroutine]/11 and /13: the copies' lifetime ends
    // right after the promise's). At the final suspend point no local is
    // alive, so only the second half runs.
    {
        auto state_is = [&](long long v) {
            auto cmp = make_node(NodeKind::BinaryOp, src);
            cmp->punct_id = PunctuatorId::Equal;
            cmp->children.push_back(
                make_arrow_access(frame_ref(frame_param, src), "state", src));
            cmp->children.push_back(make_state_value(static_cast<int>(v), src));
            return cmp;
        };
        auto cmp = make_node(NodeKind::BinaryOp, src);
        cmp->punct_id = PunctuatorId::LogicalOr;
        cmp->children.push_back(state_is(coroutine_frame::kStateUnwind));
        cmp->children.push_back(state_is(coroutine_frame::kStateDestroy));
        auto body = make_block(src);
        for (auto it = unwind_fields.rbegin(); it != unwind_fields.rend(); ++it) {
            body->children.push_back(end_if_alive(st, frame_param, *it, src));
        }
        {
            auto if_destroy = make_node(NodeKind::IfStmt, src);
            if_destroy->children.push_back(state_is(coroutine_frame::kStateDestroy));
            if_destroy->children.push_back(state_objects_end());
            body->children.push_back(std::move(if_destroy));
        }
        body->children.push_back(make_return_stmt(nullptr, src));
        auto if_stmt = make_node(NodeKind::IfStmt, src);
        if_stmt->children.push_back(std::move(cmp));
        if_stmt->children.push_back(std::move(body));
        out->children.push_back(std::move(if_stmt));
    }

    // `if (__frame->state == -4) goto __coro_final;` — the final await
    // that follows `promise.unhandled_exception()` ([dcl.fct.def.coroutine]
    // /5), entered by the interpreter once the handler returned
    // (cps_interp.cpp `__cpplet_coro_resume`).
    {
        auto cmp = make_node(NodeKind::BinaryOp, src);
        cmp->punct_id = PunctuatorId::Equal;
        cmp->children.push_back(
            make_arrow_access(frame_ref(frame_param, src), "state", src));
        cmp->children.push_back(make_state_value(
            static_cast<int>(coroutine_frame::kStateFinal), src));
        auto if_stmt = make_node(NodeKind::IfStmt, src);
        if_stmt->children.push_back(std::move(cmp));
        if_stmt->children.push_back(make_goto_stmt(final_label, src));
        out->children.push_back(std::move(if_stmt));
    }

    // Dispatcher: `if (__frame->state == k) goto __coro_resume_k;`
    // for each assigned suspend state — or `goto __coro_try_j;` for one
    // inside a `try` (`route_resumes_into_tries`).
    for (int k = 1; k <= max_state; ++k) {
        auto cmp = make_node(NodeKind::BinaryOp, src);
        cmp->punct_id = PunctuatorId::Equal;
        cmp->children.push_back(
            make_arrow_access(frame_ref(frame_param, src), "state", src));
        auto k_lit = make_node(NodeKind::IntegerLit, src);
        k_lit->int_value = k;
        cmp->children.push_back(std::move(k_lit));

        std::string lbl_raw = "__coro_resume_" + std::to_string(k);
        std::string_view lbl = st.intern(lbl_raw);
        if (auto t = resume_targets.label.find(k); t != resume_targets.label.end())
            lbl = t->second;
        auto gt = make_goto_stmt(lbl, src);

        auto if_stmt = make_node(NodeKind::IfStmt, src);
        if_stmt->children.push_back(std::move(cmp));
        if_stmt->children.push_back(std::move(gt));
        out->children.push_back(std::move(if_stmt));
    }

    // Initial-suspend protocol — spilled when the field's type is
    // known (i.e. promise's `initial_suspend` return type resolved).
    {
        NodePtr init_call = with_operator(make_call(
            make_member_access(promise_ref(frame_param, src),
                                "initial_suspend", src),
            {}, src), init_operator_operand);
        std::vector<NodePtr> init_proto;
        if (!init_spill_field.empty()) {
            init_proto = build_spilled_protocol(st, std::move(init_call),
                                                   frame_param, initial_state,
                                                   init_spill_field, src,
                                                   kStoreSlotNumber, init_kind);
        } else {
            init_proto = build_suspend_protocol(st, std::move(init_call),
                                                   frame_param,
                                                   initial_state, src);
        }
        end_awaiter(init_proto, init_spill_field, std::move(init_raise));
        for (auto& s : init_proto) out->children.push_back(std::move(s));
    }

    // Splice the user body's children flat into the resume body so
    // suspend-point labels created by `rewrite_co_constructs` are
    // direct siblings of the dispatcher's gotos.
    if (user_body && user_body->kind == NodeKind::Block) {
        for (auto& c : user_body->children) {
            if (c) out->children.push_back(std::move(c));
        }
    } else if (user_body) {
        out->children.push_back(std::move(user_body));
    }

    // __coro_final: {}
    out->children.push_back(make_label_stmt(final_label, nullptr, src));

    // __frame->state = -1;  (handle.done() == true henceforth)
    {
        auto assign = make_node(NodeKind::BinaryOp, src);
        assign->punct_id = PunctuatorId::Assign;
        assign->children.push_back(
            make_arrow_access(frame_ref(frame_param, src), "state", src));
        auto neg = make_node(NodeKind::UnaryOp, src);
        neg->punct_id = PunctuatorId::Minus;
        auto one = make_node(NodeKind::IntegerLit, src);
        one->int_value = 1;
        neg->children.push_back(std::move(one));
        assign->children.push_back(std::move(neg));
        out->children.push_back(make_expr_stmt(std::move(assign), src));
    }

    // Final-suspend protocol — spilled when available.
    {
        NodePtr fin_call = with_operator(make_call(
            make_member_access(promise_ref(frame_param, src),
                                "final_suspend", src),
            {}, src), final_operator_operand);
        std::vector<NodePtr> fin_proto;
        // stored_state = -1: suspending HERE is what `done()` means.
        // The `state = -1` written at `__coro_final:` above must
        // survive the suspension instead of being clobbered by the
        // slot number (#273).
        if (!final_spill_field.empty()) {
            fin_proto = build_spilled_protocol(st, std::move(fin_call),
                                                  frame_param, final_state,
                                                  final_spill_field, src,
                                                  /*stored_state=*/-1,
                                                  final_kind);
        } else {
            fin_proto = build_suspend_protocol(st, std::move(fin_call),
                                                  frame_param,
                                                  final_state, src,
                                                  /*stored_state=*/-1);
        }
        end_awaiter(fin_proto, final_spill_field, std::move(final_raise));
        for (auto& s : fin_proto) out->children.push_back(std::move(s));
    }

    // #2992 — [dcl.fct.def.coroutine]/11: a final awaiter that does not
    // suspend (`suspend_never`, an `await_suspend` answering `false`)
    // lets control flow off the end of the coroutine, which destroys
    // the coroutine state. No local is alive here, so what ends is the
    // promise and the parameter copies. A suspending final awaiter
    // returned above, and leaves them to `destroy()`.
    out->children.push_back(state_objects_end());

    return out;
}

// #2973 — a parameter's type after [dcl.fct]/5 adjustment: `T a[N]` (or
// `cv T a[]`) is a `cv T*`, a function type `R f(A)` a pointer to it,
// anything else itself. The type of the parameter's frame copy
// ([dcl.fct.def.coroutine]/13 copies the PARAMETER, which is a pointer).
// Mirrors deduce.cpp's adjustment of a deduced function type.
NodePtr adjusted_param_type(const Node& type) {
    const Node* t = &type;
    std::vector<KeywordId> array_cv;
    while (t->kind == NodeKind::QualifiedType && !t->children.empty()
           && t->children[0]) {
        array_cv.push_back(t->keyword_id);
        t = t->children[0].get();
    }
    const bool array = t->kind == NodeKind::ArrayType && !t->children.empty()
                       && t->children[0];
    if (!array && t->kind != NodeKind::FunctionType) return deep_copy(type);
    auto ptr = make_node(NodeKind::PointerType, type);
    NodePtr pointee = deep_copy(array ? *t->children[0] : *t);
    if (array) {
        for (KeywordId cv : array_cv) {
            auto q = make_node(NodeKind::QualifiedType, type);
            q->keyword_id = cv;
            q->children.push_back(std::move(pointee));
            pointee = std::move(q);
        }
    }
    ptr->children.push_back(std::move(pointee));
    return ptr;
}

// Whether a parameter of this declared type is adjusted to a pointer.
bool param_type_is_adjusted(const Node& type) {
    const Node* t = &type;
    while (t->kind == NodeKind::QualifiedType && !t->children.empty()
           && t->children[0])
        t = t->children[0].get();
    return (t->kind == NodeKind::ArrayType && !t->children.empty() && t->children[0])
           || t->kind == NodeKind::FunctionType;
}

// #2626 — [dcl.fct.def.coroutine]/5: the promise is initialised by
// `promise_type(q1, …, qn)` — `*this` first for an implicit object
// member function, then an lvalue naming each parameter's copy — when
// overload resolution over that argument list finds a VIABLE
// CONSTRUCTOR, and by `promise_type()` otherwise. True when the
// constructor form applies; the caller then has the ramp build the
// promise in the frame (`build_ramp_body` step 2c) instead of the
// frame's default constructor. The probe is the `__is_constructible`
// one over the arguments' types (`T&` / `const T&` for an lvalue of `T`),
// i.e. "is `promise_type promise(q1, …, qn);` well-formed" — which is
// what clang and g++ ask: an AGGREGATE promise whose members take the
// copies is initialised from them by parenthesized aggregate
// initialization ([dcl.init.general]/16.6.2.2; clang 18 and g++ 13 give
// `struct P { int cur = -1; … }` with `g(int n)` the value `n`). An
// unnamed parameter has a copy too: `name_unnamed_coroutine_params` named
// it before scopes were built (#2973). Not handled (the default
// constructor, as before): a reference to an array or function, a pack,
// and an undecided probe.
bool promise_takes_parameter_copies(SymbolTable& st, const Node& fd,
                                    const Declaration& fn_decl,
                                    Scope* func_scope,
                                    const Node& promise_type,
                                    bool member_coro, bool& with_this) {
    with_this = false;
    if (fd.children.size() < 3 || !fd.children[2]
        || fd.children[2]->kind != NodeKind::ParamList)
        return false;
    const Node& params = *fd.children[2];
    std::vector<NodePtr> owned;
    auto lvalue_of = [&](NodePtr t) {
        auto ref = make_node(NodeKind::ReferenceType, fd);
        ref->punct_id = PunctuatorId::Amp;
        ref->children.push_back(std::move(t));
        owned.push_back(std::move(ref));
    };
    const bool explicit_object = !params.children.empty() && params.children[0]
        && params.children[0]->kind == NodeKind::ParamDecl
        && params.children[0]->keyword_id == KeywordId::This;
    if (member_coro && !static_member_fn(fn_decl) && !explicit_object) {
        Declaration* owner = func_scope->parent ? func_scope->parent->owning_decl
                                                : nullptr;
        if (!owner) return false;
        with_this = true;
        auto cls = make_name_ref(owner->name, fd);
        cls->resolved_decl = owner;
        if (fn_decl.is_const_method) {
            auto q = make_node(NodeKind::QualifiedType, fd);
            q->keyword_id = KeywordId::Const;
            q->children.push_back(std::move(cls));
            cls = std::move(q);
        }
        lvalue_of(std::move(cls));
    }
    for (const NodePtr& p : params.children) {
        if (!p || p->kind != NodeKind::ParamDecl) continue;
        if (p->children.size() < 2 || !p->children[0] || !p->children[1]
            || p->children[1]->kind != NodeKind::NameRef || p->is_pack)
            return false;
        const Node* t = p->children[0].get();
        if (t->kind == NodeKind::ReferenceType) {
            if (t->children.empty() || !t->children[0]) return false;
            t = t->children[0].get();
            if (t->kind == NodeKind::ArrayType || t->kind == NodeKind::FunctionType)
                return false;
            lvalue_of(deep_copy(*t));
            continue;
        }
        // #2973 — the copy of an array or function parameter is the
        // POINTER the parameter is ([dcl.fct]/5).
        lvalue_of(adjusted_param_type(*t));
    }
    if (owned.empty()) return false;   // `promise_type()` either way
    std::vector<const Node*> arg_types;
    for (const NodePtr& t : owned) arg_types.push_back(t.get());
    bool undecided = false;
    const bool viable = can_construct_type(promise_type, arg_types, st, func_scope,
                                           /*require_trivial=*/false,
                                           /*require_nothrow=*/false,
                                           /*copy_init=*/false, &undecided);
    return viable && !undecided;
}

// Does the destructor of class type `t` provably do nothing? True for a
// class without bases whose members are functions, aliases and static or
// scalar data only and that declares no destructor (`std::suspend_always`).
bool destruction_does_nothing(SymbolTable& st, const Node* t, const Scope* at) {
    const Declaration* cls = class_named_by(st, t, at);
    if (!cls || !cls->bases.empty() || !cls->ast_node) return false;
    const Node* body = nullptr;
    for (const NodePtr& c : cls->ast_node->children)
        if (c && c->kind == NodeKind::ClassBody) body = c.get();
    if (!body) return false;
    for (const NodePtr& m : body->children) {
        const Node* c = m.get();
        if (c && c->kind == NodeKind::DeclModifierList && !c->children.empty())
            c = c->children.back().get();
        if (!c) continue;
        switch (c->kind) {
            case NodeKind::FuncDef: case NodeKind::CtorDef: case NodeKind::CtorDecl:
            case NodeKind::FuncDecl: case NodeKind::AccessSpec: case NodeKind::TypedefDecl:
                break;
            case NodeKind::VarDecl:
                if (c->children.empty() || !c->children[0]
                    || (c->children[0]->kind != NodeKind::PointerType
                        && (c->children[0]->kind != NodeKind::BuiltinType
                            || c->children[0]->keyword_id == KeywordId::Auto)))
                    return false;
                break;
            default:
                return false;
        }
    }
    return true;
}

// Build the ramp body for the original FuncDef. The ramp:
//   __CoroFrame_<fn>* __frame = new __CoroFrame_<fn>;
//   __frame->state = 0;
//   int __built = 0;
//   try {
//       __frame->arg_<p> = <p>;  __built = 1;  …          (each parameter)
//       __frame->promise = <promise_type __promise(…)>;  __built = n + 1;
//       R __ret = __frame->promise.get_return_object();
//       __built = -1;                       // the frame looks after itself now
//       __cpplet_coro_resume(__frame);
//       return __ret;
//   } catch (...) {
//       <the first __built of them end, in reverse order>
//       <the storage goes, unless __built is -1>
//       throw;
//   }
// The parameter copies come before the promise ([dcl.fct.def.coroutine]/13),
// and an exception before the initial suspend point ends what exists (/5, /11).
NodePtr build_ramp_body(SymbolTable& st, Node& fd, Scope* func_scope,
                          std::string_view frame_class_name,
                          std::string_view resume_fn_name,
                          bool member_coro,
                          const Node* promise_type,
                          bool promise_ctor_args,
                          bool promise_ctor_this) {
    const Node& src = fd;
    auto out = make_block(src);

    // 1. __CoroFrame_<fn>* __frame = new __CoroFrame_<fn>;
    auto frame_class_ref = make_name_ref(frame_class_name, src);
    auto frame_ptr_type = std::make_unique<Node>();
    frame_ptr_type->kind = NodeKind::PointerType;
    frame_ptr_type->start_loc = src.start_loc;
    frame_ptr_type->end_loc = src.end_loc;
    frame_ptr_type->children.push_back(std::move(frame_class_ref));

    auto new_expr = std::make_unique<Node>();
    new_expr->kind = NodeKind::NewExpr;
    new_expr->start_loc = src.start_loc;
    new_expr->end_loc = src.end_loc;
    new_expr->children.push_back(make_name_ref(frame_class_name, src));

    auto frame_var = make_var_decl(std::move(frame_ptr_type),
                                     st.intern("__frame"),
                                     std::move(new_expr), src);
    Node& frame_var_ref = *frame_var;
    out->children.push_back(std::move(frame_var));
    Declaration* ramp_frame =
        register_local(st, func_scope, st.intern("__frame"), frame_var_ref);

    // 1a. __cpplet_coro_init(__frame);  — the frame is one of this class
    {
        std::vector<NodePtr> args;
        args.push_back(frame_ref(ramp_frame, src));
        out->children.push_back(make_expr_stmt(
            make_call(make_name_ref("__cpplet_coro_init", src), std::move(args), src), src));
    }

    // 2. __frame->state = 0;
    {
        auto assign = make_node(NodeKind::BinaryOp, src);
        assign->punct_id = PunctuatorId::Assign;
        assign->children.push_back(
            make_arrow_access(frame_ref(ramp_frame, src), "state", src));
        auto zero = make_node(NodeKind::IntegerLit, src);
        zero->int_value = 0;
        assign->children.push_back(std::move(zero));
        out->children.push_back(make_expr_stmt(std::move(assign), src));
    }

    // 2a. __frame->__this = this;  (member coroutines only)
    //     The interpreter's `__cpplet_coro_resume` reads this slot
    //     back out to supply the receiver when it dispatches into
    //     the resume method.
    if (member_coro) {
        auto assign = make_node(NodeKind::BinaryOp, src);
        assign->punct_id = PunctuatorId::Assign;
        assign->children.push_back(make_arrow_access(
            frame_ref(ramp_frame, src), st.intern("__this"), src));
        assign->children.push_back(make_node(NodeKind::ThisExpr, src));
        out->children.push_back(make_expr_stmt(std::move(assign), src));
    }

    // 2a'. int __built = 0; — how many of the frame's objects exist.
    auto int_type = make_node(NodeKind::BuiltinType, src);
    int_type->keyword_id = KeywordId::Int;
    auto built_var = make_var_decl(std::move(int_type), st.intern("__built"),
                                   make_state_value(0, src), src);
    Declaration* const built = register_local(st, func_scope, st.intern("__built"), *built_var);
    out->children.push_back(std::move(built_var));
    auto built_ref = [&] {
        auto r = make_name_ref(built->name, src);
        r->resolved_decl = built;
        return r;
    };
    auto body = make_block(src);
    auto now_built = [&](int n) {
        auto set = make_node(NodeKind::BinaryOp, src);
        set->punct_id = PunctuatorId::Assign;
        set->children.push_back(built_ref());
        set->children.push_back(make_state_value(n, src));
        body->children.push_back(make_expr_stmt(std::move(set), src));
    };
    // The members to end, in the order they are built.
    std::vector<std::string_view> objects;

    // 2b. Copy each ramp parameter into its `__frame->arg_<name>`
    //     slot so the resume function (which only sees `__frame`)
    //     can still read them.
    Node* frame_body = frame_classbody(func_scope->parent, frame_class_name);
    if (fd.children.size() >= 3
        && fd.children[2]->kind == NodeKind::ParamList) {
        for (const NodePtr& p : fd.children[2]->children) {
            if (!p || p->kind != NodeKind::ParamDecl) continue;
            if (p->children.size() < 2) continue;
            const Node& pname = *p->children[1];
            if (pname.kind != NodeKind::NameRef) continue;
            // Find the ramp param's Declaration so the NameRef we
            // emit binds to the same `var_map_` entry as the
            // param-list seed at lower time.
            Declaration* pdecl = nullptr;
            if (auto* hits = func_scope->find_direct(pname.text)) {
                for (Declaration* d : *hits) {
                    if (d && d->ast_node == p.get()) { pdecl = d; break; }
                }
            }
            if (!pdecl) continue;
            std::string fld_raw = "arg_" + std::string(pname.text);
            std::string_view fld = st.intern(fld_raw);
            auto assign = make_node(NodeKind::BinaryOp, src);
            assign->punct_id = PunctuatorId::Assign;
            // #2070 — [dcl.fct.def.coroutine]/13: the frame's copy of a
            // parameter is INITIALISED from it (ast.h).
            assign->is_init_assign = true;
            assign->children.push_back(make_arrow_access(
                frame_ref(ramp_frame, src), fld, src));
            auto rhs = make_name_ref(pname.text, src);
            rhs->resolved_decl = pdecl;
            // [dcl.fct.def.coroutine]/13 — the copy of a by-value
            // parameter is direct-initialised from an XVALUE referring to
            // the parameter (`static_cast<T&&>(p)`: a class is
            // move-constructed into the frame, #2095); a reference
            // parameter's copy is a reference to the same object, bound
            // by the store (ir `lower_init_store`, #2505).
            const Node* ptype = p->children[0].get();
            if (ptype && ptype->kind != NodeKind::ReferenceType
                && !param_type_is_adjusted(*ptype)
                && !p->is_pack) {
                auto rref = make_node(NodeKind::ReferenceType, src);
                rref->punct_id = PunctuatorId::LogicalAnd;
                rref->children.push_back(deep_copy(*ptype));
                auto cast = make_node(NodeKind::NamedCast, src);
                cast->text = st.intern("static_cast");
                cast->keyword_id = KeywordId::StaticCast;
                cast->children.push_back(std::move(rref));
                cast->children.push_back(std::move(rhs));
                rhs = std::move(cast);
            }
            assign->children.push_back(std::move(rhs));
            body->children.push_back(make_expr_stmt(std::move(assign), src));
            if (ptype && ptype->kind != NodeKind::ReferenceType) {
                objects.push_back(fld);
                now_built(static_cast<int>(objects.size()));
            }
            // The member is constructed by this store, never by the
            // frame's default constructor (ast.h `is_init_assign` on a
            // frame member VarDecl): built there too, a class copy was
            // constructed twice and destroyed once.
            if (frame_body)
                for (const NodePtr& m : frame_body->children)
                    if (m && m->kind == NodeKind::VarDecl && m->children.size() >= 2
                        && m->children[1] && m->children[1]->text == fld) {
                        m->is_init_assign = true;
                        break;
                    }
        }
    }

    // 2c. #2626 — [dcl.fct.def.coroutine]/5: the promise, constructed from
    //     `*this` and the parameter copies when
    //     `promise_takes_parameter_copies` found a viable constructor, else
    //     default-initialised:
    //       __frame->promise = <P __promise(*this, __frame->arg_p…)>;
    //     A constructing store whose right operand is the declaration
    //     (the spilled-local form, `lower_init_store`): the declaration
    //     picks the constructor and builds the object IN the member,
    //     which the frame's constructor leaves alone (`is_init_assign` on
    //     the member, `process_funcdef`).
    if (promise_type) {
        NodePtr paren;
        if (promise_ctor_args) {
            paren = make_node(NodeKind::ParenGroup, src);
            auto args = make_arg_list(src);
            if (promise_ctor_this) {
                auto deref = make_node(NodeKind::UnaryOp, src);
                deref->punct_id = PunctuatorId::Star;
                deref->children.push_back(make_node(NodeKind::ThisExpr, src));
                args->children.push_back(std::move(deref));
            }
            for (const NodePtr& p : fd.children[2]->children) {
                if (!p || p->kind != NodeKind::ParamDecl) continue;
                std::string fld_raw = "arg_" + std::string(p->children[1]->text);
                args->children.push_back(make_arrow_access(
                    frame_ref(ramp_frame, src), st.intern(fld_raw), src));
            }
            paren->children.push_back(std::move(args));
        }
        auto decl = make_var_decl(deep_copy(*promise_type),
                                  st.intern("__promise"), std::move(paren), src);
        register_local(st, func_scope, st.intern("__promise"), *decl);
        auto assign = make_node(NodeKind::BinaryOp, src);
        assign->punct_id = PunctuatorId::Assign;
        assign->is_init_assign = true;
        assign->children.push_back(promise_ref(ramp_frame, src));
        assign->children.push_back(std::move(decl));
        body->children.push_back(make_expr_stmt(std::move(assign), src));
        objects.push_back("promise");
        now_built(static_cast<int>(objects.size()));
    }

    // 3. R __ret = __frame->promise.get_return_object();
    auto return_type_clone = deep_copy(*fd.children[0]);
    auto ret_init = make_call(
        make_member_access(promise_ref(ramp_frame, src),
                            "get_return_object", src),
        {}, src);
    auto ret_var = make_var_decl(std::move(return_type_clone),
                                   st.intern("__ret"),
                                   std::move(ret_init), src);
    Node& ret_var_ref = *ret_var;
    body->children.push_back(std::move(ret_var));
    Declaration* ramp_ret =
        register_local(st, func_scope, st.intern("__ret"), ret_var_ref);
    now_built(-1);

    // 4. __cpplet_coro_resume(__frame);
    //    Routes the initial resume through the same intrinsic
    //    `handle.resume()` uses, so the interp's implicit
    //    `try { body } catch (...) { promise.unhandled_exception(); }`
    //    wrapper covers the initial entry too.
    (void)resume_fn_name;  // resume function is found by interp via name pattern
    {
        std::vector<NodePtr> args;
        args.push_back(frame_ref(ramp_frame, src));
        auto call = make_call(
            make_name_ref(st.intern("__cpplet_coro_resume"), src),
            std::move(args), src);
        body->children.push_back(make_expr_stmt(std::move(call), src));
    }

    // 5. return __ret;
    auto ret_ref = make_name_ref(ramp_ret->name, src);
    ret_ref->resolved_decl = ramp_ret;
    // /7 — `get_return_object()` initialises the call's result: `__ret` is
    // that object, not a local to move from.
    ret_ref->is_init_assign = true;
    body->children.push_back(make_return_stmt(std::move(ret_ref), src));

    // 6. The handler: what exists ends, the last built first.
    auto undo = make_block(src);
    auto when_over = [&](int n, NodePtr what) {
        auto cmp = make_node(NodeKind::BinaryOp, src);
        cmp->punct_id = PunctuatorId::Greater;
        cmp->children.push_back(built_ref());
        cmp->children.push_back(make_state_value(n, src));
        auto when = make_node(NodeKind::IfStmt, src);
        when->children.push_back(std::move(cmp));
        when->children.push_back(std::move(what));
        undo->children.push_back(std::move(when));
    };
    for (std::size_t k = objects.size(); k-- > 0;) {
        auto end = make_node(NodeKind::ExprStmt, src);
        end->ends_spilled_local = true;
        end->children.push_back(make_arrow_access(frame_ref(ramp_frame, src), objects[k], src));
        when_over(static_cast<int>(k), std::move(end));
    }
    auto release = make_node(NodeKind::DeleteExpr, src);
    release->ends_spilled_local = true;
    release->children.push_back(frame_ref(ramp_frame, src));
    when_over(-1, make_expr_stmt(std::move(release), src));
    undo->children.push_back(make_expr_stmt(make_node(NodeKind::ThrowExpr, src), src));
    auto clause = make_node(NodeKind::CatchClause, src);
    clause->punct_id = PunctuatorId::Ellipsis;
    clause->children.push_back(std::move(undo));
    auto guarded = make_node(NodeKind::TryStmt, src);
    guarded->children.push_back(std::move(body));
    guarded->children.push_back(std::move(clause));
    out->children.push_back(std::move(guarded));
    return out;
}

NodePtr build_frame_class(SymbolTable& st, const Node& fd,
                            std::string_view class_name,
                            const Node& return_type,
                            std::string_view owner_class);
NodePtr build_resume_fn(const Node& fd, std::string_view fn_name,
                          std::string_view frame_class_name);

// #1305 — the frame class and resume function of a member coroutine of a
// class-template INSTANCE, made at `lower_coroutines` time: the pre-scope
// `synth_walk` never enters a class template's body (its member types
// are dependent there), so an instance's member had none. Both are built
// from the instance member's own (substituted) signature, as
// `lower_coroutine_template_instances` builds them for a function
// template's instance, registered in the instance's class scope, and
// spliced into its body in front of the member once the walk is done
// (`splice_instance_member_frames`): the walk is iterating that body.
// The resume function is a member, static for a static coroutine, and
// the frame's `__this` names the instance class. Null when `owner` is
// no class-template instance or its body is not found.
struct PendingMemberFrame {
    Node* body;          // the instance's ClassBody
    const Node* before;  // the member (or its DeclModifierList) in it
    NodePtr frame;
    NodePtr resume;
};
std::vector<PendingMemberFrame> pending_member_frames;

// #1305 — the key `synth_walk` gave each coroutine whose frame class and
// resume function it made before scopes were built. Overloads share a
// name (`Gen f(int)`, `Gen f(int, int)`), and so the key
// `coro_synth_key` derives from it: the second one made takes the first
// free `_2`, `_3` … suffix, and `process_funcdef` reads the key back
// here instead of deriving it again. Keys are unique across the whole
// translation unit, because a frame class is linked to its resume
// function by name over the whole module (src/ir/module_facts.cpp
// `link_coroutine_frames`).
std::unordered_map<const Node*, std::string> synth_key_of;
std::unordered_set<std::string> synth_keys_used;

// A class-template instance, or a class nested in one (`O<int>::I`):
// `synth_walk` made no frame for its members, which
// `synth_instance_member_frame` makes after resolution.
bool in_class_instance(const Scope* s) {
    for (; s; s = s->parent)
        if (s->kind == ScopeKind::Class && s->owning_decl
            && s->owning_decl->is_specialization)
            return true;
    return false;
}

Declaration* synth_instance_member_frame(SymbolTable& st, Node& fd,
                                         const Declaration& fn_decl, Scope* owner,
                                         std::string_view frame_class_name,
                                         std::string_view resume_fn_name,
                                         bool template_instance = false) {
    if (!owner || owner->kind != ScopeKind::Class || !owner->owning_decl) return nullptr;
    const Declaration* cls = owner->owning_decl;
    if (cls->is_template || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl)
        return nullptr;
    // The instance itself, or a class nested in one (`O<int>::I`) — or
    // any class, for a member defined out of line (`Gen O::f() { … }`),
    // which `synth_walk` never saw inside the class.
    // Or the closure of a lambda in a template instance, which
    // instantiation made after scopes were built (instantiate.cpp
    // `synthesize_for_lambda`).
    // #1419 — or the instance of a member function TEMPLATE (`P::mt<int>`,
    // a generic lambda's `operator()<int>`): the registry holds it, not the
    // class body, so its frame class and resume function go at the body's
    // end like an out-of-line definition's.
    const bool out_of_line =
        template_instance
        || (fd.children[1] && fd.children[1]->kind == NodeKind::QualifiedName);
    if (!in_class_instance(owner) && !out_of_line && !is_closure_class_decl(*cls->ast_node))
        return nullptr;
    Node* body = nullptr;
    for (const NodePtr& c : cls->ast_node->children)
        if (c && c->kind == NodeKind::ClassBody) body = c.get();
    if (!body) return nullptr;
    const Node* before = nullptr;
    for (const NodePtr& c : body->children) {
        if (!c) continue;
        if (c.get() == &fd
            || (c->kind == NodeKind::DeclModifierList && !c->children.empty()
                && c->children.back().get() == &fd)) {
            before = c.get();
            break;
        }
    }
    // An out-of-line definition is not in the class body: its frame
    // class and resume function go at the body's end.
    if (!before && !out_of_line) return nullptr;
    // A friend defined in the class has no implicit object either.
    const bool is_static = static_member_fn(fn_decl)
        || std::find(cls->hidden_friends.begin(), cls->hidden_friends.end(), &fn_decl)
               != cls->hidden_friends.end();
    NodePtr frame = build_frame_class(st, fd, frame_class_name, *fd.children[0],
                                      is_static ? std::string_view{} : cls->name);
    if (!is_static) {
        // `__this`'s pointee is the instance itself, which no lookup of
        // its spelling (`TT<int>`) finds: pin it.
        Node* fb = frame->children.size() > 1 ? frame->children[1].get() : nullptr;
        Node* this_field = fb && fb->children.size() > coroutine_frame::kThis
                               ? fb->children[coroutine_frame::kThis].get() : nullptr;
        if (!this_field || this_field->children.empty() || !this_field->children[0]
            || this_field->children[0]->children.empty())
            return nullptr;
        this_field->children[0]->children[0]->resolved_decl = cls;
    }
    NodePtr resume = build_resume_fn(fd, resume_fn_name, frame_class_name);
    Node* resume_fd = resume.get();
    if (is_static) {
        auto mods = make_node(NodeKind::DeclModifierList, fd);
        auto kw = make_node(NodeKind::TokenKw, fd);
        kw->keyword_id = KeywordId::Static;
        mods->children.push_back(std::move(kw));
        mods->children.push_back(std::move(resume));
        resume = std::move(mods);
    }
    register_declaration(st, *frame, owner);
    register_declaration(st, *resume, owner);
    pending_member_frames.push_back({body, before, std::move(frame), std::move(resume)});
    Declaration* d = find_resume_decl(owner, resume_fn_name);
    return d && d->ast_node == resume_fd ? d : nullptr;
}

// The tree `lower_coroutines` lowers, for `synth_namespace_frame`.
Node* lowering_root = nullptr;

// The statement list holding `target` as a direct child (or wrapped in
// a DeclModifierList), searched through namespace bodies from `n`;
// `at` is set to that child.
Node* namespace_list_holding(Node& n, const Node* target, const Node*& at) {
    for (const NodePtr& c : n.children) {
        if (!c) continue;
        if (c.get() == target
            || (c->kind == NodeKind::DeclModifierList && !c->children.empty()
                && c->children.back().get() == target)) {
            at = c.get();
            return &n;
        }
        if (c->kind == NodeKind::NamespaceDecl)
            for (const NodePtr& nc : c->children)
                if (nc && nc->kind == NodeKind::NamespaceBody)
                    if (Node* hit = namespace_list_holding(*nc, target, at)) return hit;
    }
    return nullptr;
}

// A namespace function defined out of line with a qualified name
// (`Gen ns::q(int k) { … }`): `synth_walk` skips such a definition, so
// its frame class and resume function are made here, in the namespace
// the function belongs to — in front of its declaration there
// (`namespace ns { Gen q(int); }`), where a definition written inside
// the namespace would have had them.
Declaration* synth_namespace_frame(SymbolTable& st, Node& fd, const Declaration& fn_decl,
                                   Scope* ns, std::string_view frame_class_name,
                                   std::string_view resume_fn_name) {
    if (!ns || ns->kind != ScopeKind::Namespace || !lowering_root || !fn_decl.ast_node
        || fn_decl.ast_node == &fd)
        return nullptr;
    const Node* before = nullptr;
    Node* body = namespace_list_holding(*lowering_root, fn_decl.ast_node, before);
    if (!body) return nullptr;
    NodePtr frame = build_frame_class(st, fd, frame_class_name, *fd.children[0], {});
    NodePtr resume = build_resume_fn(fd, resume_fn_name, frame_class_name);
    Node* resume_fd = resume.get();
    register_declaration(st, *frame, ns);
    register_declaration(st, *resume, ns);
    pending_member_frames.push_back({body, before, std::move(frame), std::move(resume)});
    Declaration* d = find_resume_decl(ns, resume_fn_name);
    return d && d->ast_node == resume_fd ? d : nullptr;
}

void splice_instance_member_frames() {
    for (PendingMemberFrame& p : pending_member_frames) {
        std::size_t i = 0;
        while (i < p.body->children.size() && p.body->children[i].get() != p.before) ++i;
        p.body->children.insert(p.body->children.begin() + static_cast<std::ptrdiff_t>(i),
                                std::move(p.resume));
        p.body->children.insert(p.body->children.begin() + static_cast<std::ptrdiff_t>(i),
                                std::move(p.frame));
    }
    pending_member_frames.clear();
}

// #1305 — the member of class scope `cls` named `name` that the
// out-of-line definition `fd` defines, when the name is overloaded: the
// one function whose declared parameter types are `fd`'s, compared
// structurally (`types_equal`); null when none or several match.
const Declaration* out_of_line_member_of(const Node& fd, const Scope& cls,
                                         std::string_view name) {
    const auto* hits = cls.find_direct(name);
    if (!hits || fd.children.size() < 3 || !fd.children[2]
        || fd.children[2]->kind != NodeKind::ParamList)
        return nullptr;
    const std::vector<const Node*> want = param_decls(*fd.children[2]);
    const Declaration* found = nullptr;
    for (const Declaration* d : *hits) {
        if (!d || d->kind != DeclKind::Function) continue;
        const Node* pl = function_param_list(*d);
        if (!pl) continue;
        const std::vector<const Node*> have = param_decls(*pl);
        if (have.size() != want.size()) continue;
        bool same = true;
        for (std::size_t i = 0; i < have.size() && same; ++i)
            same = !have[i]->children.empty() && !want[i]->children.empty()
                   && have[i]->children[0] && want[i]->children[0]
                   && types_equal(*have[i]->children[0], *want[i]->children[0]);
        if (!same) continue;
        if (found) return nullptr;
        found = d;
    }
    return found;
}

// `synth_key`, when given, names the frame class and resume function
// instead of the key `coro_synth_key` derives from the function's name
// (#738: two overloaded function templates can have instances of one
// name, `over<int>`).
//
// `member_template_instance` (#1419) is the Declaration of an instance of
// a member function template (`lower_coroutine_template_instances`): the
// registry's, which no name lookup in the class finds.
void process_funcdef(SymbolTable& st, Node& fd, Diagnostics& diag,
                     std::string_view given_key = {},
                     Declaration* member_template_instance = nullptr) {
    if (fd.children.size() < 4) return;
    Scope* func_scope = st.scope_for(&fd);
    if (!func_scope || !func_scope->parent) return;
    Declaration* fn_decl = member_template_instance;
    std::string_view fn_name = coroutine_name_of(fd);
    // #1305 — an out-of-line member definition (`Gen Outer::f() { … }`):
    // its scope is the class's (scope_builder), and its frame class and
    // resume function become members of that class
    // (`synth_instance_member_frame`).
    const bool out_of_line = fn_name.empty() && fd.children[1]
                             && fd.children[1]->kind == NodeKind::QualifiedName
                             && !fd.children[1]->children.empty()
                             && fd.children[1]->children.back()
                             && fd.children[1]->children.back()->kind == NodeKind::NameRef
                             && (func_scope->parent->kind == ScopeKind::Class
                                 || func_scope->parent->kind == ScopeKind::Namespace);
    if (out_of_line) fn_name = fd.children[1]->children.back()->text;
    if (!fn_name.empty() && !fn_decl) {
        if (auto* hits = func_scope->parent->find_direct(fn_name)) {
            for (Declaration* d : *hits) {
                if (d->ast_node == &fd) { fn_decl = d; break; }
            }
        }
    }
    // #1305 — a friend defined in its class (a hidden friend): its scope
    // is the class's, its Declaration the enclosing namespace's, where
    // ordinary lookup does not see it (scope_builder), so the class
    // lists it (`hidden_friends`). No resolution pass walked it, so its
    // promise type is named here.
    bool hidden_friend = false;
    if (!fn_decl && !fn_name.empty() && func_scope->parent->kind == ScopeKind::Class
        && func_scope->parent->owning_decl) {
        for (Declaration* d : func_scope->parent->owning_decl->hidden_friends)
            if (d && d->ast_node == &fd && d->kind == DeclKind::Function) fn_decl = d;
        hidden_friend = fn_decl != nullptr;
        if (hidden_friend && fd.children[3] && body_has_co(*fd.children[3])) {
            fn_decl->is_coroutine = true;
            if (!fn_decl->promise_type_node && fd.children[0]) {
                auto qn = make_node(NodeKind::QualifiedName, *fd.children[0]);
                qn->children.push_back(deep_copy(*fd.children[0]));
                qn->children.push_back(make_name_ref(st.intern("promise_type"), *fd.children[0]));
                fn_decl->promise_type_node = std::move(qn);
            }
        }
    }
    // The definition is not the member's declaration: its name is pinned
    // to it, which scope_builder never marked as a coroutine (it saw a
    // body-less declaration).
    if (!fn_decl && out_of_line) {
        const Declaration* m = fd.children[1]->resolved_decl;
        // An overloaded name is not pinned: the member whose declared
        // parameter types are the definition's.
        if (!m) m = out_of_line_member_of(fd, *func_scope->parent, fn_name);
        if (m && m->kind == DeclKind::Function && m->owning_scope == func_scope->parent
            && fd.children[3] && body_has_co(*fd.children[3])) {
            fn_decl = const_cast<Declaration*>(m);
            fn_decl->is_coroutine = true;
            if (!fn_decl->promise_type_node && fd.children[0]) {
                auto qn = make_node(NodeKind::QualifiedName, *fd.children[0]);
                qn->children.push_back(deep_copy(*fd.children[0]));
                qn->children.push_back(make_name_ref(st.intern("promise_type"), *fd.children[0]));
                fn_decl->promise_type_node = std::move(qn);
            }
        }
    }
    if (!fn_decl || !fn_decl->is_coroutine) return;
    // #1419 — a function TEMPLATE defined out of line (`template<class T>
    // Gen ns::tq(T k) { … }`) is a pattern whose scope is the namespace's,
    // not the template parameters': only its instances are lowered
    // (`lower_coroutine_template_instances`).
    if (fn_decl->is_template && !member_template_instance) return;
    // A member of a class TEMPLATE, or of a class nested in one, is a
    // pattern: only its instances' members are lowered
    // (`lower_class_instance_member_coroutines`).
    for (const Scope* s = func_scope->parent; s; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams) return;
        if (s->kind == ScopeKind::Class && s->owning_decl && s->owning_decl->is_template)
            return;
    }
    // #3287 — the promise its frame was given through the trait.
    if (NodePtr via = promise_type_via_traits(fd)) fn_decl->promise_type_node = std::move(via);
    if (!fn_decl->promise_type_node) {
        DiagnosticLocation loc;
        loc.line = fd.start_loc.line;
        loc.column = fd.start_loc.column;
        diag.error(loc, "coroutine return type has no nested 'promise_type' "
                          "(needed to lower the body)");
        return;
    }

    // Names from the synth-frames pre-scope pass.
    std::string_view owner_class = owner_class_of(func_scope);
    std::string synth_key = given_key.empty()
        ? coro_synth_key(owner_class, fn_name)
        : std::string(given_key);
    const auto made = given_key.empty() ? synth_key_of.find(&fd) : synth_key_of.end();
    if (made != synth_key_of.end()) synth_key = made->second;
    // No frame was made for an out-of-line definition or a member of a
    // class-template instance before scopes were built, so one already
    // in the class is another overload's: the second takes the first
    // free `_2`, `_3` … suffix.
    else if ((out_of_line || member_template_instance || in_class_instance(func_scope->parent))
             && given_key.empty()) {
        const std::string base_key = synth_key;
        for (int n = 2; func_scope->parent->find_direct(st.intern("__CoroFrame_" + synth_key))
                        || synth_keys_used.count(synth_key);
             ++n)
            synth_key = base_key + "_" + std::to_string(n);
        synth_keys_used.insert(synth_key);
    }
    std::string_view frame_class_name =
        st.intern("__CoroFrame_" + synth_key);
    std::string_view resume_fn_name = st.intern("__" + synth_key + "_resume");
    std::string_view final_label = st.intern("__coro_final");

    // Locate the synth'd resume function + its __frame param.
    Declaration* resume_decl =
        find_resume_decl(func_scope->parent, resume_fn_name);
    if (!resume_decl && func_scope->parent->kind == ScopeKind::Namespace && out_of_line)
        resume_decl = synth_namespace_frame(st, fd, *fn_decl, func_scope->parent,
                                            frame_class_name, resume_fn_name);
    if (!resume_decl)
        resume_decl = synth_instance_member_frame(st, fd, *fn_decl, func_scope->parent,
                                                  frame_class_name, resume_fn_name,
                                                  member_template_instance != nullptr);
    if (!resume_decl) {
        DiagnosticLocation loc;
        loc.line = fd.start_loc.line;
        loc.column = fd.start_loc.column;
        diag.error(loc, "internal: synthesised coroutine resume function not "
                          "registered");
        return;
    }
    Node& resume_fd = const_cast<Node&>(*resume_decl->ast_node);
    Scope* resume_scope = st.scope_for(&resume_fd);
    Declaration* frame_param = find_frame_param(resume_scope);
    if (!frame_param) {
        DiagnosticLocation loc;
        loc.line = fd.start_loc.line;
        loc.column = fd.start_loc.column;
        diag.error(loc, "internal: synthesised resume function lacks "
                          "'__frame' parameter");
        return;
    }

    // …and the one a frame made just above was given.
    if (NodePtr via = promise_type_via_traits(fd)) fn_decl->promise_type_node = std::move(via);

    // Tier 3 — awaiter spilling: look up the promise's
    // initial_suspend / final_suspend / yield_value method return
    // types from its class scope; if a single overload's return
    // type resolves, add a matching field to the frame class so
    // the protocol can spill the awaiter into it (single eval).
    const Declaration* promise_cls = resolve_promise_class(
        st, func_scope, *fn_decl->promise_type_node);
    Node* frame_body = frame_classbody(func_scope->parent, frame_class_name);
    std::string_view init_spill_field;
    std::string_view final_spill_field;
    std::string_view yield_spill_field_local;
    AwaitSuspend init_kind;
    AwaitSuspend final_kind;
    AwaitSuspend yield_kind;
    const Scope* promise_scope = class_member_scope(st, promise_cls);
    // #2993 — [dcl.fct.def.coroutine]/5 awaits `promise.initial_suspend()`
    // and `promise.final_suspend()`, and [expr.yield]/1 `promise.
    // yield_value(V)`, as `co_await` does ([expr.await]/3.3): a selected
    // `operator co_await` applied to the result is the awaiter, and its
    // declared return type the awaiter's type. `rt` is the method's
    // declared return type; the operand `with_operator` records it for
    // the protocol builders, which apply the operator to the call.
    const Node* init_operator_operand = nullptr;
    const Node* final_operator_operand = nullptr;
    const Node* yield_operator_operand_local = nullptr;
    std::vector<NodePtr> operator_awaiter_types;
    auto awaiter_type_of = [&](const Node* rt, const Node*& with_operator) {
        NodePtr t = deep_copy(*rt);
        NodePtr call = make_name_ref(st.intern("__cpplet_awaitable"), fd);
        NodePtr o = apply_operator_co_await(st, std::move(call), t, fd, func_scope);
        if (!o || o->kind == NodeKind::NameRef) return rt;   // no operator
        with_operator = rt;
        if (!t) return static_cast<const Node*>(nullptr);
        operator_awaiter_types.push_back(std::move(t));
        return static_cast<const Node*>(operator_awaiter_types.back().get());
    };
    if (promise_cls && frame_body) {
        if (const Node* rt0 = promise_method_return_type(st, promise_cls,
                                                          "initial_suspend")) {
            const Node* rt = awaiter_type_of(rt0, init_operator_operand);
            std::string_view fld = st.intern("__awaiter_init");
            if (rt && add_awaiter_field(st, frame_body, rt, fld, fd)) {
                init_spill_field = fld;
                init_kind = await_suspend_result(st, rt, promise_scope);
            }
        }
        if (const Node* rt0 = promise_method_return_type(st, promise_cls,
                                                          "final_suspend")) {
            const Node* rt = awaiter_type_of(rt0, final_operator_operand);
            std::string_view fld = st.intern("__awaiter_final");
            if (rt && add_awaiter_field(st, frame_body, rt, fld, fd)) {
                final_spill_field = fld;
                final_kind = await_suspend_result(st, rt, promise_scope);
            }
        }
        if (const Node* rt0 = promise_method_return_type(st, promise_cls,
                                                          "yield_value")) {
            const Node* rt = awaiter_type_of(rt0, yield_operator_operand_local);
            std::string_view fld = st.intern("__awaiter_yield");
            if (rt && add_awaiter_field(st, frame_body, rt, fld, fd)) {
                yield_spill_field_local = fld;
                yield_kind = await_suspend_result(st, rt, promise_scope);
            }
        }
    }
    yield_spill_field = yield_spill_field_local;
    yield_operator_operand = yield_operator_operand_local;
    yield_suspend = yield_kind;
    coro_promise_cls = promise_cls;
    // Expose the frame's ClassBody so the walker can splice new
    // `__awaiter_K` fields for user-level `co_await E` spilling.
    coro_frame_body_for_spill = frame_body;
    coro_awaiter_flagged.clear();
    coro_frame_scope_for_spill = frame_class_scope(func_scope->parent, frame_class_name);
    coro_user_body_scope = func_scope;
    coro_resume_scope = resume_scope;

    // Rewrite co_* in the user body, with frame_param as the frame.
    // State numbering: 1 reserved for initial_suspend, 2..M for
    // user-body co_awaits, M+1 for final_suspend. Reset the counter
    // first, claim 1 for initial_suspend, walk the body so it claims
    // 2..M, then claim M+1 for final_suspend.
    NodePtr user_body = std::move(fd.children[3]);
    // A function-try-block is the one statement of the body: a `try` like
    // any other in a statement list (`route_resumes_into_tries`).
    if (user_body && user_body->kind == NodeKind::TryStmt) {
        auto wrap = make_block(*user_body);
        wrap->children.push_back(std::move(user_body));
        user_body = std::move(wrap);
    }
    spell_object_calls_as_member_calls(st, *user_body, func_scope, func_scope);
    // [stmt.return.coroutine]/3: when the promise declares `return_void`,
    // flowing off the end of the function-body is a `co_return;`, after
    // the body's compound statement has ended — its locals are destroyed
    // first, then `return_void()` is called (as g++ and clang++ order it).
    // Without one it is undefined, and nothing is called. A body that
    // already ends with `co_return` needs no second one. Appended once the
    // body's lifetime ends are written down (below).
    const bool flows_off_to_return_void =
        !class_functions(st, promise_cls, "return_void").empty()
        && user_body->kind == NodeKind::Block
        && (user_body->children.empty() || !user_body->children.back()
            || user_body->children.back()->kind != NodeKind::CoReturnStmt);
    co_await_counter = 0;
    coro_temporary_counter = 0;
    int initial_state = ++co_await_counter;   // 1
    // Tier 4 — flatten control-flow that carries suspends. Each
    // `if (cond) { … co_yield … }` becomes `if (!cond) goto
    // __endif_K; … __endif_K: {}` so the co_* protocol's resume
    // labels live at the same Block level as the dispatcher's
    // gotos (cpplet's Goto search is direct-children only, then
    // walks UP — it never descends into nested blocks).
    drop_local_attributes(*user_body);
    {
        int sb_counter = 0;
        split_structured_bindings(st, *user_body, func_scope, sb_counter);
    }
    move_implicitly_movable_co_return_operands(st, *user_body, func_scope);
    lifetime_end_at_jump.clear();
    co_return_handler_exits.clear();
    after_try.clear();
    handler_exit_counter = 0;
    goto_targets = {};
    collect_goto_targets(*user_body);
    {
        std::vector<LifetimeFrame> frames;
        mark_local_lifetime_ends(*user_body, frames, func_scope);
    }
    end_lifetimes_at_gotos(*user_body);
    goto_targets = {};
    if (flows_off_to_return_void)
        user_body->children.push_back(make_node(NodeKind::CoReturnStmt, *user_body));
    flatten_label_counter = 0;
    flatten_co_control_flow(st, *user_body);
    // Generic local spilling: any VarDecl now at user_body's top
    // level (including ones lifted from for-loop init clauses)
    // moves to a heap-frame field so its value survives across
    // suspends. NameRefs then route through the field.
    std::vector<SpilledLocal> spilled;
    std::vector<BindingStore> binding_stores;
    int local_counter = 0;
    if (frame_body) {
        constants_kept_local.clear();
        collect_constants_kept_local(func_scope, *user_body, false, false);
        spill_locals(st, *user_body, func_scope, frame_body,
                       frame_class_scope(func_scope->parent, frame_class_name),
                       frame_param, spilled, binding_stores, local_counter);
        spill_nested_constants(st, *user_body, func_scope, frame_body,
                               frame_class_scope(func_scope->parent, frame_class_name),
                               frame_param, spilled, binding_stores, local_counter);
        rewrite_local_refs(*user_body, spilled, frame_param);
    }
    rewrite_co_constructs(*user_body, frame_param, final_label, st);
    if (frame_body)
        deduce_spilled_placeholders(st, *frame_body,
                                    frame_class_scope(func_scope->parent, frame_class_name),
                                    spilled);
    insert_handler_exits(*user_body);
    after_try.clear();
    // The `co_return` rewrite above emitted the lifetime ends of the
    // locals it leaves (`goto_ending_lifetimes`), naming them — route
    // those names through the frame too (idempotent on the rest).
    if (frame_body) rewrite_local_refs(*user_body, spilled, frame_param);
    bind_spilled_bindings(*user_body, binding_stores, frame_param);
    std::vector<std::string_view> unwind_fields = add_liveness_flags(
        st, *user_body, spilled, frame_body,
        frame_class_scope(func_scope->parent, frame_class_name), frame_param);
    // An awaiter alive at a suspension is newer than every local alive
    // there: the unwind entry, which ends them in reverse, ends it first.
    unwind_fields.insert(unwind_fields.end(), coro_awaiter_flagged.begin(),
                         coro_awaiter_flagged.end());
    coro_awaiter_flagged.clear();
    // #3284 — the initial and the final awaiter end with their own await
    // expression ([dcl.fct.def.coroutine]/5: `co_await initial_suspend()`
    // and `co_await final_suspend()` are full-expressions), or, suspended
    // there, with the coroutine state. `raise` is the statement that marks
    // one alive; null when its end does nothing.
    NodePtr init_raise, final_raise;
    if (frame_body && coro_frame_body_for_spill == frame_body) {
        std::vector<std::string_view> ends;
        auto raise = [&](std::string_view field) -> NodePtr {
            if (field.empty()) return nullptr;
            for (const NodePtr& m : frame_body->children)
                if (m && m->kind == NodeKind::VarDecl && m->children.size() >= 2
                    && m->children[1] && m->children[1]->text == field
                    && destruction_does_nothing(st, m->children[0].get(), func_scope))
                    return nullptr;
            coro_awaiter_ends = &ends;
            NodePtr r = track_awaiter(st, frame_param, field, fd);
            coro_awaiter_ends = nullptr;
            return r;
        };
        if ((init_raise = raise(init_spill_field))) unwind_fields.push_back(init_spill_field);
        if ((final_raise = raise(final_spill_field))) unwind_fields.push_back(final_spill_field);
        coro_awaiter_flagged.clear();
    }
    ResumeTargets resume_targets;
    {
        std::vector<int> states;
        std::vector<Node*> open_exits;
        route_resumes_into_tries(st, *user_body, frame_param, resume_scope,
                                 unwind_fields, resume_targets, states, open_exits);
        // Out of every routed `try`, a `destroy()` goes on with the unwind
        // entry: the locals outside them, then the state's own objects.
        for (Node* e : open_exits) {
            auto assign = make_node(NodeKind::BinaryOp, fd);
            assign->punct_id = PunctuatorId::Assign;
            assign->children.push_back(make_arrow_access(frame_ref(frame_param, fd),
                                                         "state", fd));
            assign->children.push_back(make_state_value(
                static_cast<int>(coroutine_frame::kStateDestroy), fd));
            e->children.push_back(make_expr_stmt(std::move(assign), fd));
            e->children.push_back(make_goto_stmt(st.intern("__coro_unwind"), fd));
        }
    }
    int final_state = ++co_await_counter;
    int max_state = co_await_counter;
    yield_spill_field = {};
    yield_suspend = AwaitSuspend{};
    yield_operator_operand = nullptr;
    coro_promise_cls = nullptr;
    coro_frame_body_for_spill = nullptr;
    coro_frame_scope_for_spill = nullptr;
    coro_user_body_scope = nullptr;
    coro_resume_scope = nullptr;

    // Collect the ramp's parameter Declarations. Body references
    // through these get rerouted to `__frame->arg_<name>` so the
    // resume function — which only knows `__frame` — can still see
    // them.
    std::vector<Declaration*> ramp_params;
    if (fd.children.size() >= 3
        && fd.children[2]->kind == NodeKind::ParamList) {
        for (const NodePtr& p : fd.children[2]->children) {
            if (!p || p->kind != NodeKind::ParamDecl) continue;
            if (p->children.size() < 2) continue;
            const Node& nm = *p->children[1];
            if (nm.kind != NodeKind::NameRef) continue;
            if (auto* hits = func_scope->find_direct(nm.text)) {
                for (Declaration* d : *hits) {
                    if (d && d->ast_node == p.get()) {
                        ramp_params.push_back(d);
                        break;
                    }
                }
            }
        }
    }
    rewrite_param_refs(st, *user_body, ramp_params, frame_param);
    route_lambda_captures(st, *user_body, spilled, ramp_params, frame_param);
    // Their frame copies, which `destroy()` ends (#2688). A reference
    // parameter's copy is a reference ([dcl.fct.def.coroutine]/13): it
    // ends nothing.
    std::vector<std::string_view> param_fields;
    for (const Declaration* d : ramp_params) {
        const Node* pt = d->ast_node && !d->ast_node->children.empty()
                             ? d->ast_node->children[0].get() : nullptr;
        if (pt && pt->kind == NodeKind::ReferenceType) continue;
        param_fields.push_back(st.intern("arg_" + std::string(d->name)));
    }

    // The user body's VarDecls have Declarations in the ORIGINAL
    // function's scope hierarchy. Mirror them into resume_scope
    // so the lowerer's `lower_var_decl` find_direct call succeeds.
    expose_user_locals(st, *user_body, func_scope, resume_scope);

    // Resume function gets the wrapped body. Explicitly bind the
    // synth'd block to the resume function's scope — without this,
    // stale `node_to_scope_` entries from the destroyed empty body
    // (whose memory the allocator may reuse for our new block) can
    // bleed in via `scope_for`.
    resume_fd.children[3] = build_resume_body(st, fd, frame_param,
                                                 std::move(user_body),
                                                 final_label,
                                                 initial_state, final_state,
                                                 max_state,
                                                 init_spill_field,
                                                 final_spill_field,
                                                 unwind_fields,
                                                 param_fields,
                                                 resume_targets,
                                                 init_kind, final_kind,
                                                 init_operator_operand,
                                                 final_operator_operand,
                                                 func_scope,
                                                 std::move(init_raise),
                                                 std::move(final_raise));
    st.bind_node_scope(resume_fd.children[3].get(), resume_scope);

    // Original FuncDef body becomes the ramp; same scope-binding
    // hygiene as above.
    // #2626 — the promise is built from the parameter copies when a
    // constructor takes them. Either way the ramp's store constructs the
    // frame's `promise` member (slot `kPromise`, `build_frame_class`), after
    // the copies, and not the frame's default constructor.
    const Node* promise_type = nullptr;
    bool promise_ctor_args = false, promise_ctor_this = false;
    if (frame_body && frame_body->children.size() > coroutine_frame::kPromise) {
        Node* pm = frame_body->children[coroutine_frame::kPromise].get();
        if (pm && pm->kind == NodeKind::VarDecl && pm->children.size() >= 2
            && pm->children[0] && pm->children[1]
            && pm->children[1]->text == "promise") {
            pm->is_init_assign = true;
            promise_type = pm->children[0].get();
            promise_ctor_args = promise_takes_parameter_copies(
                st, fd, *fn_decl, func_scope, *promise_type,
                !owner_class.empty() && !hidden_friend, promise_ctor_this);
        }
    }
    fd.children[3] = build_ramp_body(st, fd, func_scope,
                                       frame_class_name, resume_fn_name,
                                       !owner_class.empty()
                                           && !static_member_fn(*fn_decl) && !hidden_friend,
                                       promise_type, promise_ctor_args, promise_ctor_this);
    st.bind_node_scope(fd.children[3].get(), func_scope);

    fn_decl->is_coroutine = false;  // rewrite consumed it
}

NodePtr build_frame_class(SymbolTable& st, const Node& fd,
                            std::string_view class_name,
                            const Node& return_type,
                            std::string_view owner_class);
NodePtr build_resume_fn(const Node& fd, std::string_view fn_name,
                          std::string_view frame_class_name);

// #738 — a coroutine FUNCTION TEMPLATE. `synth_coroutine_frames` runs
// before any instance exists and leaves a TemplateDecl alone (its
// parameter types are dependent), and the walk above sees only the main
// tree, so an instance's body kept its `co_yield` / `co_await` /
// `co_return` (a Placeholder at run time). Each instance of a free
// function template whose body is a coroutine gets here what the
// pre-scope pass gives an ordinary coroutine: a frame class and a resume
// function built from the instance's own (substituted) signature, named
// from its key (`coro_synth_key`), registered in the scope the instance's
// declaration lives in (`register_declaration`) and spliced into the
// translation unit right after the template, so the lowerer collects them
// as ordinary definitions; then `process_funcdef` lowers the instance as
// it lowers any coroutine. Not handled yet: a member function template of
// a class (its resume function must be a member of that class), a
// coroutine lambda, a function template whose instance has no name node.
void lower_coroutine_template_instances(SymbolTable& st, Node& root,
                                        Diagnostics& diag) {
    const InstanceRegistry* registry = st.instance_registry();
    if (!registry) return;
    // Where the translation unit holds each function template, in tree
    // order: the frame class and resume function of an instance go right
    // after it, in the same namespace body, so they are named like any
    // declaration there. Built on the first coroutine instance.
    struct Held { const Node* pattern; Node* body; std::size_t index; };
    std::vector<Held> held;
    bool indexed = false;
    std::function<void(Node&)> index = [&](Node& n) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            Node* c = n.children[i].get();
            if (!c) continue;
            if (c->kind == NodeKind::TemplateDecl && !c->children.empty()
                && c->children.back()
                && c->children.back()->kind == NodeKind::FuncDef) {
                held.push_back({c->children.back().get(), &n, i});
            } else if (c->kind == NodeKind::NamespaceDecl) {
                for (auto& nc : c->children)
                    if (nc && nc->kind == NodeKind::NamespaceBody) index(*nc);
            }
        }
    };
    // Splices made per holder, so an index taken before them still lands
    // after its template.
    std::unordered_map<Node*, std::vector<std::pair<std::size_t, NodePtr>>> splices;
    const std::size_t n_entries = registry->entries().size();
    for (std::size_t k = 0; k < n_entries; ++k) {
        Instance* inst = registry->entries()[k].get();
        if (!inst || inst->pruned || inst->superseded_closure_decoy || !inst->tree
            || !inst->decl)
            continue;
        Node& fd = *inst->tree;
        Declaration* fn_decl = inst->decl;
        if (fd.kind != NodeKind::FuncDef || fd.children.size() < 4 || !fd.children[1]
            || coroutine_name_of(fd).empty())
            continue;
        if (fn_decl->kind != DeclKind::Function || fn_decl->ast_node != &fd) continue;
        Scope* func_scope = st.scope_for(&fd);
        if (!func_scope || !func_scope->parent) continue;
        Scope* parent_scope = func_scope->parent;
        // #1419 — the instance of a member function TEMPLATE (`P::mt<int>`,
        // `R<int>::mt<int>`, a generic lambda's `operator()<int>`): its
        // frame class and resume function are members of the class
        // (`synth_instance_member_frame`), and no resolution pass marked
        // it a coroutine, so it is marked here as an instance member is
        // (`lower_class_instance_member_coroutines`).
        if (parent_scope->kind == ScopeKind::Class) {
            if (!fd.children[0] || !fd.children[3] || !body_has_co(*fd.children[3])) continue;
            fn_decl->is_coroutine = true;
            if (!fn_decl->promise_type_node) {
                auto qn = make_node(NodeKind::QualifiedName, *fd.children[0]);
                qn->children.push_back(deep_copy(*fd.children[0]));
                qn->children.push_back(make_name_ref(st.intern("promise_type"), *fd.children[0]));
                fn_decl->promise_type_node = std::move(qn);
            }
            process_funcdef(st, fd, diag, {}, fn_decl);
            continue;
        }
        if (!fn_decl->is_coroutine || fd.children[1]->kind != NodeKind::NameRef) continue;
        // The template the instance came from — a TemplateDecl of the
        // same scope whose function's name the instance's key extends
        // with `<…>` — and where it is held.
        if (!indexed) { index(root); indexed = true; }
        Node* at = nullptr;
        std::size_t at_index = 0;
        for (const Held& h : held) {
            const Node* pat = h.pattern;
            if (pat->children.size() < 2 || !pat->children[1]
                || pat->children[1]->kind != NodeKind::NameRef)
                continue;
            const Scope* pat_scope = st.scope_for(pat);
            const Scope* pat_parent = pat_scope ? pat_scope->parent : nullptr;
            while (pat_parent && pat_parent->kind == ScopeKind::TemplateParams)
                pat_parent = pat_parent->parent;
            if (pat_parent != parent_scope) continue;
            std::string_view inst_name = fd.children[1]->text;
            std::string_view pat_name = pat->children[1]->text;
            if (inst_name.size() <= pat_name.size()
                || inst_name.substr(0, pat_name.size()) != pat_name
                || inst_name[pat_name.size()] != '<')
                continue;
            at = h.body;
            at_index = h.index;
            break;
        }
        if (!at) continue;
        // Instances of two overloaded templates can share a key
        // (`over<int>` of `over(T)` and of `over(T, T)`): the second
        // takes the first free `_2`, `_3` … suffix.
        const std::string base_key = coro_synth_key({}, fd.children[1]->text);
        std::string key = base_key;
        for (int n = 2; parent_scope->find_direct(st.intern("__CoroFrame_" + key)); ++n)
            key = base_key + "_" + std::to_string(n);
        std::string_view class_name = st.intern("__CoroFrame_" + key);
        std::string_view resume_name = st.intern("__" + key + "_resume");
        NodePtr frame = build_frame_class(st, fd, class_name, *fd.children[0], {});
        NodePtr resume = build_resume_fn(fd, resume_name, class_name);
        register_declaration(st, *frame, parent_scope);
        register_declaration(st, *resume, parent_scope);
        auto& list = splices[at];
        list.emplace_back(at_index, std::move(frame));
        list.emplace_back(at_index, std::move(resume));
        process_funcdef(st, fd, diag, key);
    }
    for (auto& [at, list] : splices) {
        // Insert back to front so earlier indices stay valid; nodes of
        // one template keep their order (frame class, resume function).
        std::stable_sort(list.begin(), list.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        std::size_t i = 0;
        while (i < list.size()) {
            std::size_t j = i;
            while (j < list.size() && list[j].first == list[i].first) ++j;
            const std::size_t pos = list[i].first + 1;
            for (std::size_t m = j; m-- > i;)
                at->children.insert(at->children.begin() + static_cast<std::ptrdiff_t>(pos),
                                    std::move(list[m].second));
            i = j;
        }
    }
}

// #1305 — the member coroutines of every class-template INSTANCE. An
// instance's class lives in the registry, not in the tree `walk` sees,
// and its members' declarations were never marked as coroutines (the
// scope walk of `resolve_coroutine_promise_types` reaches the primary
// only), so each member function defined in the instance's body whose
// body holds a `co_*` is marked here, given its promise type
// (`R::promise_type` of its substituted return type, as for any
// coroutine) and lowered by `process_funcdef`, which builds its frame
// class and resume function (`synth_instance_member_frame`).
void lower_class_instance_member_coroutines(SymbolTable& st, Diagnostics& diag) {
    const InstanceRegistry* registry = st.instance_registry();
    if (!registry) return;
    const std::size_t n_entries = registry->entries().size();
    for (std::size_t k = 0; k < n_entries; ++k) {
        Instance* inst = registry->entries()[k].get();
        if (!inst || inst->pruned || inst->superseded_closure_decoy || !inst->tree)
            continue;
        // The member functions of the instance and of the classes nested
        // in it (`O<int>::I::g`) — and the call operator of a closure
        // instantiation made for a lambda in the instance, a class
        // template's or a function template's: such a closure is
        // appended to the instance's tree (instantiate.cpp
        // `synthesize_for_lambda`), after scopes were built, so
        // `synth_walk` never saw it.
        std::vector<Node*> members;
        std::function<void(const Node&)> collect = [&](const Node& cls) {
            for (const NodePtr& c : cls.children) {
                if (!c || c->kind != NodeKind::ClassBody) continue;
                for (const NodePtr& m : c->children) {
                    Node* f = m.get();
                    if (f && f->kind == NodeKind::ClassDecl) {
                        collect(*f);
                        continue;
                    }
                    if (f && f->kind == NodeKind::DeclModifierList && !f->children.empty())
                        f = f->children.back().get();
                    if (f && f->kind == NodeKind::FuncDef && f->children.size() >= 4
                        && f->children[0] && f->children[3] && body_has_co(*f->children[3])
                        && !coroutine_name_of(*f).empty()
                        && (f->children[1]->kind == NodeKind::NameRef
                            || is_closure_class_decl(cls)))
                        members.push_back(f);
                }
            }
        };
        if (inst->tree->kind == NodeKind::ClassDecl) collect(*inst->tree);
        for (const NodePtr& c : inst->tree->children)
            if (c && is_closure_class_decl(*c)) collect(*c);
        for (Node* f : members) {
            Scope* fs = st.scope_for(f);
            if (!fs || !fs->parent || fs->parent->kind != ScopeKind::Class) continue;
            Declaration* d = nullptr;
            if (auto* hits = fs->parent->find_direct(coroutine_name_of(*f)))
                for (Declaration* h : *hits)
                    if (h && h->kind == DeclKind::Function && h->ast_node == f) d = h;
            // A friend defined in the class (`process_funcdef`).
            if (!d && fs->parent->owning_decl)
                for (Declaration* h : fs->parent->owning_decl->hidden_friends)
                    if (h && h->kind == DeclKind::Function && h->ast_node == f) d = h;
            if (!d) continue;
            d->is_coroutine = true;
            if (!d->promise_type_node) {
                auto qn = make_node(NodeKind::QualifiedName, *f->children[0]);
                qn->children.push_back(deep_copy(*f->children[0]));
                qn->children.push_back(make_name_ref(st.intern("promise_type"), *f->children[0]));
                d->promise_type_node = std::move(qn);
            }
            process_funcdef(st, *f, diag);
        }
    }
}

void walk(SymbolTable& st, Node& n, Diagnostics& diag) {
    switch (n.kind) {
        case NodeKind::FuncDef:
            process_funcdef(st, n, diag);
            // Fall through so nested classes inside the function body
            // (rare) still get walked.
            break;
        default:
            break;
    }
    for (auto& c : n.children) {
        if (c) walk(st, *c, diag);
    }
}

}  // namespace

void lower_coroutines(SymbolTable& st, Node& root, Diagnostics& diag) {
    lowering_root = &root;
    walk(st, root, diag);
    lower_class_instance_member_coroutines(st, diag);
    splice_instance_member_frames();
    lower_coroutine_template_instances(st, root, diag);
    splice_instance_member_frames();   // #1419 — member template instances'
    lowering_root = nullptr;
}

// ============================================================
// Tier 2 — frame-class synthesis (runs before build_scopes).
// ============================================================

namespace {

// Walk-detection: does this function body have any co_*? Mirrors
// the scope_builder's `body_has_co_construct` so the two passes
// classify the same set of functions. Duplicated here so the
// pre-scope pass doesn't have to link against scope_builder's
// helpers (which take SymbolTable& and assume `current` scope).
bool body_has_co(const Node& body) {
    switch (body.kind) {
        case NodeKind::CoAwaitExpr:
        case NodeKind::CoYieldExpr:
        case NodeKind::CoReturnStmt:
            return true;
        case NodeKind::LambdaExpr:
        case NodeKind::DecltypeExpr:
        case NodeKind::NoexceptExpr:
        case NodeKind::SizeofExpr:
            return false;
        default:
            break;
    }
    for (const NodePtr& c : body.children) {
        if (c && body_has_co(*c)) return true;
    }
    return false;
}

// #3249 — [dcl.fct.def.coroutine]/4: the promise type is
// `std::coroutine_traits<R, P1, …, Pn>::promise_type`, which the primary
// template (std/coroutine) collapses to `R::promise_type`. A coroutine is
// spelled through the trait only when a user SPECIALISATION of it provably
// matches its signature `<R, P1, …, Pn>` (`traits_specialisation_matches`);
// every other coroutine keeps `R::promise_type`, exactly as before — routing
// an unmatched one through the primary (`typename R::promise_type`) gave
// its frame a promise the rest of the lowering did not agree with. Decided
// where the frame class is built. For one built after scopes (an
// instance's, an out-of-line definition's) nothing instantiates the trait
// any more, so it is used only when its class exists by then: a full
// specialisation, or an instance something else named — a coroutine
// TEMPLATE's body names it for its own instances
// (`name_traits_in_templates`).
// `traits_promise_fns` keeps the trait spelling of each function whose
// frame was, for `promise_type_via_traits`.
struct TraitsSpecialisation {
    const Node* args = nullptr;                // its TemplateArgList
    std::vector<std::string_view> params;      // its template parameters' names
    std::vector<bool> param_is_pack;
};
std::vector<TraitsSpecialisation> traits_specialisations;
std::unordered_map<const Node*, NodePtr> traits_promise_fns;
// Set while `synth_coroutine_frames` walks the tree, before scopes exist:
// the names of the namespaces and classes around the walk's position (an
// unnamed one is empty).
bool traits_before_scopes = false;
std::vector<std::string_view> traits_owner_path;

bool names_coroutine_traits(const Node& n) {
    const Node* h = &n;
    if (h->kind == NodeKind::QualifiedName && !h->children.empty()) h = h->children.back().get();
    return h && h->kind == NodeKind::NameRef && h->text == "coroutine_traits";
}

// The TemplateArgList of a ClassDecl named `coroutine_traits<…>` (an
// explicit or partial specialisation; the primary is named plainly).
const Node* traits_specialisation_args(const Node& cd) {
    if (cd.kind != NodeKind::ClassDecl || cd.children.empty() || !cd.children[0]
        || cd.children[0]->kind != NodeKind::TemplateId || cd.children[0]->children.size() < 2
        || !cd.children[0]->children[0] || !names_coroutine_traits(*cd.children[0]->children[0])
        || !cd.children[0]->children[1]
        || cd.children[0]->children[1]->kind != NodeKind::TemplateArgList)
        return nullptr;
    return cd.children[0]->children[1].get();
}

// Every specialisation of `coroutine_traits` in `n`, with the template
// parameters of the declaration that introduces it.
void collect_traits_specialisations(const Node& n) {
    switch (n.kind) {
        case NodeKind::FuncDef: case NodeKind::CtorDef: case NodeKind::DtorDef:
        case NodeKind::Block:
            return;
        default:
            break;
    }
    if (n.kind == NodeKind::TemplateDecl && !n.children.empty() && n.children.back()) {
        if (const Node* args = traits_specialisation_args(*n.children.back())) {
            TraitsSpecialisation spec;
            spec.args = args;
            for (const NodePtr& c : n.children) {
                if (!c || c->kind != NodeKind::TemplateParamList) continue;
                for (const NodePtr& tp : c->children) {
                    const Node* nm = nullptr;
                    if (tp)
                        for (const NodePtr& x : tp->children)
                            if (x && x->kind == NodeKind::NameRef) nm = x.get();
                    spec.params.push_back(nm ? nm->text : std::string_view{});
                    spec.param_is_pack.push_back(tp && tp->is_pack);
                }
            }
            traits_specialisations.push_back(std::move(spec));
            return;
        }
    }
    if (const Node* args = traits_specialisation_args(n)) {
        TraitsSpecialisation spec;
        spec.args = args;
        traits_specialisations.push_back(std::move(spec));
        return;
    }
    for (const NodePtr& c : n.children)
        if (c) collect_traits_specialisations(*c);
}

// The type a parameter contributes to the trait's arguments: its declared
// type, or null when it cannot be spelled as written — a pack, an array or
// function parameter the adjustment of [dcl.fct]/5 would rewrite, and a
// top-level cv-qualified one, which g++ drops from the trait's argument
// (`int`) and clang keeps (`const int`), so neither reading is a proof.
const Node* trait_param_type(const Node& p) {
    if (p.kind != NodeKind::ParamDecl || p.is_pack || p.children.empty() || !p.children[0])
        return nullptr;
    const Node* t = p.children[0].get();
    if (t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ArrayType
        || t->kind == NodeKind::FunctionType)
        return nullptr;
    return t;
}

// The names of the scopes around the function `fd`, outermost first, once
// scopes are built; its class the last. Empty names as `traits_owner_path`.
std::vector<std::string_view> scope_owner_path(SymbolTable& st, const Node& fd) {
    std::vector<std::string_view> out;
    const Scope* fs = st.scope_for(&fd);
    for (const Scope* s = fs ? fs->parent : nullptr; s && s->kind != ScopeKind::Global;
         s = s->parent) {
        std::string_view name;
        if (s->kind == ScopeKind::Class && s->owning_decl) {
            name = s->owning_decl->name;
            // An instance's name is no name node (`TT<int>`).
            if (name.find('<') != std::string_view::npos) name = {};
        } else if (s->kind == ScopeKind::Namespace && s->ast_node
                   && !s->ast_node->children.empty() && s->ast_node->children[0]
                   && s->ast_node->children[0]->kind == NodeKind::NameRef) {
            name = s->ast_node->children[0]->text;
        }
        out.insert(out.begin(), name);
    }
    return out;
}

// [dcl.fct.def.coroutine]/4, [over.match.funcs]/4 — the type of the
// implicit object parameter of the non-static member function `fd` of the
// class at `path`: `S&`, `const S&` for a `const` member, `S&&` for a
// `&&`-qualified one, with `S` spelled by its full path (`ns::S`). Null
// when the class has none (an unnamed scope around it).
NodePtr implicit_object_type(const Node& fd, const std::vector<std::string_view>& path) {
    if (path.empty() || fd.is_volatile_method) return nullptr;
    NodePtr t;
    if (path.size() == 1) {
        t = make_name_ref(path[0], fd);
    } else {
        t = make_node(NodeKind::QualifiedName, fd);
        for (std::string_view n : path) t->children.push_back(make_name_ref(n, fd));
    }
    for (std::string_view n : path)
        if (n.empty()) return nullptr;
    if (fd.keyword_id == KeywordId::Const) {
        auto q = make_node(NodeKind::QualifiedType, fd);
        q->keyword_id = KeywordId::Const;
        q->children.push_back(std::move(t));
        t = std::move(q);
    }
    auto ref = make_node(NodeKind::ReferenceType, fd);
    ref->punct_id = fd.punct_id == PunctuatorId::LogicalAnd ? PunctuatorId::LogicalAnd
                                                           : PunctuatorId::Amp;
    ref->children.push_back(std::move(t));
    return ref;
}

// `<R, P1, …, Pn>` of `fd`, `object` the type of its implicit object
// parameter (null: it has none); false when a parameter cannot be spelled
// (`trait_param_type`).
bool trait_signature(const Node& fd, const Node& return_type, const Node* object,
                     std::vector<const Node*>& out) {
    if (fd.children.size() < 3 || !fd.children[2]
        || fd.children[2]->kind != NodeKind::ParamList)
        return false;
    out.push_back(&return_type);
    if (object) out.push_back(object);
    const auto& ps = fd.children[2]->children;
    for (const NodePtr& p : ps) {
        if (!p) return false;
        // `R f(void)` has no parameter.
        if (ps.size() == 1 && p->kind == NodeKind::ParamDecl && p->children.size() == 1
            && p->children[0] && p->children[0]->kind == NodeKind::BuiltinType
            && p->children[0]->keyword_id == KeywordId::Void)
            break;
        const Node* t = trait_param_type(*p);
        if (!t) return false;
        out.push_back(t);
    }
    return true;
}

// Does `spec` provably match `sig`? Each argument of the specialisation
// is the signature's type spelled the same (`types_equal`), where any of
// its template parameters standing alone as a type — at the top or inside
// another type, `Task<T>` — binds the signature's type in that position,
// the same one wherever it recurs, and a trailing pack expansion of a
// parameter pack takes the rest. Anything else (another spelling of the
// same type, a pack inside a type) is no proof, and the coroutine keeps
// `R::promise_type`.
bool traits_specialisation_matches(const TraitsSpecialisation& spec,
                                   const std::vector<const Node*>& sig) {
    auto param_index = [&](const Node& a) -> int {
        if (a.kind != NodeKind::NameRef || !a.children.empty()) return -1;
        for (std::size_t i = 0; i < spec.params.size(); ++i)
            if (!spec.params[i].empty() && spec.params[i] == a.text) return static_cast<int>(i);
        return -1;
    };
    std::function<bool(const Node&)> names_param = [&](const Node& a) {
        if (param_index(a) >= 0 || a.kind == NodeKind::PackExpansion) return true;
        for (const NodePtr& c : a.children)
            if (c && names_param(*c)) return true;
        return false;
    };
    std::unordered_map<std::string_view, const Node*> bound;
    std::function<bool(const Node&, const Node&)> unify = [&](const Node& a, const Node& t) {
        const int pi = param_index(a);
        if (pi >= 0) {
            if (spec.param_is_pack[static_cast<std::size_t>(pi)]) return false;
            auto [it, fresh] = bound.emplace(a.text, &t);
            return fresh || types_equal(*it->second, t);
        }
        if (!names_param(a)) return types_equal(a, t);
        if (a.kind == NodeKind::PackExpansion || a.kind != t.kind
            || a.keyword_id != t.keyword_id || a.punct_id != t.punct_id || a.text != t.text
            || a.type_modifiers != t.type_modifiers || a.children.size() != t.children.size())
            return false;
        for (std::size_t i = 0; i < a.children.size(); ++i)
            if (!a.children[i] || !t.children[i] || !unify(*a.children[i], *t.children[i]))
                return false;
        return true;
    };
    std::size_t i = 0;
    const auto& args = spec.args->children;
    for (std::size_t k = 0; k < args.size(); ++k) {
        const Node* a = args[k].get();
        if (!a) return false;
        if (a->kind == NodeKind::PackExpansion) {
            const int pi = a->children.size() == 1 && a->children[0]
                               ? param_index(*a->children[0]) : -1;
            return pi >= 0 && spec.param_is_pack[static_cast<std::size_t>(pi)]
                   && k + 1 == args.size();
        }
        if (i >= sig.size() || !unify(*a, *sig[i])) return false;
        ++i;
    }
    return i == sig.size();
}

// `std::coroutine_traits<sig…>::promise_type`.
NodePtr traits_promise_name(const std::vector<const Node*>& sig, const Node& src) {
    auto args = make_node(NodeKind::TemplateArgList, src);
    for (const Node* t : sig) args->children.push_back(deep_copy(*t));
    auto head = make_node(NodeKind::QualifiedName, src);
    head->children.push_back(make_name_ref("std", src));
    head->children.push_back(make_name_ref("coroutine_traits", src));
    auto tid = make_node(NodeKind::TemplateId, src);
    tid->children.push_back(std::move(head));
    tid->children.push_back(std::move(args));
    auto qn = make_node(NodeKind::QualifiedName, src);
    qn->children.push_back(std::move(tid));
    qn->children.push_back(make_name_ref("promise_type", src));
    return qn;
}

// `std::coroutine_traits<R, P1, …, Pn>::promise_type` for the coroutine
// `fd` — a member of the class at the end of its owner path when `member`
// and it has an implicit object parameter — when a user specialisation
// matches its signature, else null. `matches` tells a specialisation whose
// class cannot be named yet from none.
NodePtr traits_promise_type(SymbolTable& st, const Node& fd, const Node& return_type,
                            bool member, bool* matches) {
    if (matches) *matches = false;
    if (traits_specialisations.empty()) return nullptr;
    NodePtr object;
    if (member && !ast_helpers::has_explicit_object_parameter(fd)) {
        object = implicit_object_type(
            fd, traits_before_scopes ? traits_owner_path : scope_owner_path(st, fd));
        if (!object) return nullptr;
    }
    std::vector<const Node*> sig;
    if (!trait_signature(fd, return_type, object.get(), sig)) return nullptr;
    bool matched = false;
    for (const TraitsSpecialisation& spec : traits_specialisations)
        if (traits_specialisation_matches(spec, sig)) matched = true;
    if (!matched) return nullptr;
    if (matches) *matches = true;
    NodePtr name = traits_promise_name(sig, return_type);
    if (traits_before_scopes) return name;
    // No pass resolves the name any more.
    if (!pin_traits_template(st, *name)) return nullptr;
    const Scope* fs = st.scope_for(&fd);
    const Declaration* cls =
        class_decl_for_type(*name->children[0], st, fs ? fs->parent : nullptr,
                            st.instance_registry());
    return cls && !cls->is_template && cls->introduced_scope
                   && cls->introduced_scope->kind == ScopeKind::Class
               ? std::move(name) : nullptr;
}

// Name the trait of every coroutine TEMPLATE in the tree in its own body
// (`using __cpplet_coro_traits = std::coroutine_traits<R, P1, …>::
// promise_type;`), so that an instance of it instantiates the trait for its
// own signature like any type its body names. Only in a program that
// specialises the trait. A member of a class template is not named: its
// object parameter's type is no name before instantiation.
void name_traits_in_templates(Node& n) {
    for (NodePtr& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::NamespaceDecl) {
            const bool named = !c->children.empty() && c->children[0]
                               && c->children[0]->kind == NodeKind::NameRef;
            traits_owner_path.push_back(named ? c->children[0]->text : std::string_view{});
            for (NodePtr& nc : c->children)
                if (nc && nc->kind == NodeKind::NamespaceBody) name_traits_in_templates(*nc);
            traits_owner_path.pop_back();
            continue;
        }
        if (c->kind == NodeKind::ClassDecl) {
            const bool named = !c->children.empty() && c->children[0]
                               && c->children[0]->kind == NodeKind::NameRef;
            traits_owner_path.push_back(named ? c->children[0]->text : std::string_view{});
            for (NodePtr& cc : c->children)
                if (cc && cc->kind == NodeKind::ClassBody) name_traits_in_templates(*cc);
            traits_owner_path.pop_back();
            continue;
        }
        if (c->kind != NodeKind::TemplateDecl || c->children.empty() || !c->children.back())
            continue;
        Node* fd = c->children.back().get();
        bool is_static = false;
        if (fd->kind == NodeKind::DeclModifierList && !fd->children.empty()) {
            for (const NodePtr& m : fd->children)
                if (m && m->kind == NodeKind::TokenKw
                    && (m->keyword_id == KeywordId::Static
                        || m->keyword_id == KeywordId::Friend))
                    is_static = true;
            fd = fd->children.back().get();
        }
        if (!fd || fd->kind != NodeKind::FuncDef || fd->children.size() < 4 || !fd->children[0]
            || !fd->children[3] || fd->children[3]->kind != NodeKind::Block
            || !body_has_co(*fd->children[3]) || coroutine_name_of(*fd).empty())
            continue;
        NodePtr object;
        if (n.kind == NodeKind::ClassBody && !is_static
            && !ast_helpers::has_explicit_object_parameter(*fd)) {
            object = implicit_object_type(*fd, traits_owner_path);
            if (!object) continue;
        }
        std::vector<const Node*> sig;
        if (!trait_signature(*fd, *fd->children[0], object.get(), sig)) continue;
        auto alias = make_node(NodeKind::UsingAliasDecl, *fd->children[3]);
        alias->children.push_back(make_name_ref("__cpplet_coro_traits", *fd->children[3]));
        alias->children.push_back(traits_promise_name(sig, *fd->children[3]));
        auto& stmts = fd->children[3]->children;
        stmts.insert(stmts.begin(), std::move(alias));
    }
}

// Build the AST shape `R::promise_type` — used as the type slot of
// the synthesised `promise` field. `return_type` is deep-copied so
// the field type's lifetime is independent of the FuncDef's return
// slot.
NodePtr make_promise_type_ref(const Node& return_type) {
    auto qn = std::make_unique<Node>();
    qn->kind = NodeKind::QualifiedName;
    qn->start_loc = return_type.start_loc;
    qn->end_loc = return_type.end_loc;
    qn->children.push_back(deep_copy(return_type));
    auto pt = std::make_unique<Node>();
    pt->kind = NodeKind::NameRef;
    pt->text = "promise_type";
    pt->start_loc = return_type.start_loc;
    pt->end_loc = return_type.end_loc;
    qn->children.push_back(std::move(pt));
    return qn;
}

// Build the synthesised frame class:
//
//   struct __CoroFrame_<fn> {
//       void* __ops;
//       int state;
//       R::promise_type promise;
//       <Owner>* __this;        // member coroutines only
//       <Pi> arg_<param_i>;     // one field per by-value/by-ref param
//   };
//
// Each function parameter gets a same-type field — the ramp copies
// the argument into the field, and the user body's references to
// the parameter route through `__frame->arg_<name>` so the resume
// function (which only knows `__frame`, not the original args) can
// still read them. `owner_class` is the enclosing class name for a
// member coroutine (empty otherwise); it earns a `__this` field the
// ramp fills in, which is how the interpreter recovers the receiver
// when it dispatches into the resume method.
NodePtr build_frame_class(SymbolTable& st, const Node& fd,
                            std::string_view class_name,
                            const Node& return_type,
                            std::string_view owner_class) {
    const Node& src = fd;
    auto body = std::make_unique<Node>();
    body->kind = NodeKind::ClassBody;
    body->keyword_id = KeywordId::Struct;
    body->start_loc = src.start_loc;
    body->end_loc = src.end_loc;

    auto make_field = [&](NodePtr type, std::string_view name) {
        auto vd = std::make_unique<Node>();
        vd->kind = NodeKind::VarDecl;
        vd->start_loc = src.start_loc;
        vd->end_loc = src.end_loc;
        vd->children.push_back(std::move(type));
        auto nm = std::make_unique<Node>();
        nm->kind = NodeKind::NameRef;
        nm->text = name;
        nm->start_loc = src.start_loc;
        nm->end_loc = src.end_loc;
        vd->children.push_back(std::move(nm));
        return vd;
    };

    // The first members' order is the backends' contract
    // (coroutine_frame_layout.h): __ops, state, promise, then `__this`.
    static_assert(coroutine_frame::kOps == 0 && coroutine_frame::kState == 1
                      && coroutine_frame::kPromise == 2 && coroutine_frame::kThis == 3,
                  "build_frame_class declares __ops, state, promise, __this in this order");
    auto void_t = make_node(NodeKind::BuiltinType, src);
    void_t->keyword_id = KeywordId::Void;
    auto ops_t = make_node(NodeKind::PointerType, src);
    ops_t->children.push_back(std::move(void_t));
    body->children.push_back(make_field(std::move(ops_t), "__ops"));
    auto int_t = std::make_unique<Node>();
    int_t->kind = NodeKind::BuiltinType;
    int_t->keyword_id = KeywordId::Int;
    int_t->start_loc = src.start_loc;
    int_t->end_loc = src.end_loc;
    body->children.push_back(make_field(std::move(int_t), "state"));

    // R::promise_type promise;  (#3249: or the trait's, see above)
    NodePtr promise_t;
    if (!traits_specialisations.empty()) {
        promise_t = traits_promise_type(st, fd, return_type, !owner_class.empty(), nullptr);
        if (promise_t) traits_promise_fns[&fd] = deep_copy(*promise_t);
    }
    if (!promise_t) promise_t = make_promise_type_ref(return_type);
    body->children.push_back(make_field(std::move(promise_t), "promise"));

    // <Owner>* __this;  (member coroutines only)
    if (!owner_class.empty()) {
        auto owner_ref = std::make_unique<Node>();
        owner_ref->kind = NodeKind::NameRef;
        owner_ref->text = owner_class;
        owner_ref->start_loc = src.start_loc;
        owner_ref->end_loc = src.end_loc;
        auto owner_ptr = std::make_unique<Node>();
        owner_ptr->kind = NodeKind::PointerType;
        owner_ptr->start_loc = src.start_loc;
        owner_ptr->end_loc = src.end_loc;
        owner_ptr->children.push_back(std::move(owner_ref));
        body->children.push_back(make_field(std::move(owner_ptr), "__this"));
    }

    // One field per function parameter — same type, prefixed `arg_`
    // so users' identifier choices don't collide with synth slots.
    if (fd.children.size() >= 3
        && fd.children[2]->kind == NodeKind::ParamList) {
        for (const NodePtr& p : fd.children[2]->children) {
            if (!p || p->kind != NodeKind::ParamDecl) continue;
            if (p->children.size() < 2) continue;
            const Node& ptype = *p->children[0];
            const Node& pname = *p->children[1];
            if (pname.kind != NodeKind::NameRef) continue;
            // arg_<name> field — interned so the synth NameRef's
            // string_view stays valid past this stack frame.
            std::string fld_raw = "arg_" + std::string(pname.text);
            std::string_view fld = st.intern(fld_raw);
            // #2973 — an array or function parameter's copy is the
            // pointer the parameter is ([dcl.fct]/5).
            body->children.push_back(
                make_field(adjusted_param_type(ptype), fld));
        }
    }

    auto cd = std::make_unique<Node>();
    cd->kind = NodeKind::ClassDecl;
    cd->keyword_id = KeywordId::Struct;
    cd->start_loc = src.start_loc;
    cd->end_loc = src.end_loc;

    auto name = std::make_unique<Node>();
    name->kind = NodeKind::NameRef;
    name->text = class_name;
    name->start_loc = src.start_loc;
    name->end_loc = src.end_loc;
    cd->children.push_back(std::move(name));
    cd->children.push_back(std::move(body));
    return cd;
}

// Build a placeholder resume function:
//   void __<fn>_resume(__CoroFrame_<fn>* __frame) { }
//
// The body stays empty until `lower_coroutines` (post-instantiate)
// moves the rewritten user body in. Synthesising the function shell
// here means scope-builder registers `__frame` as a parameter
// uniformly with user-written params, and `lower_coroutines` can
// look it up the same way for member-access resolution.
//
// For a member coroutine the resume fn is spliced into the class body
// and stays a NON-static member: that is what lets the moved user body
// keep naming `this`, sibling members and sibling methods through the
// ordinary member-lookup path. `__cpplet_coro_resume` (cps_interp.cpp)
// supplies the receiver from the frame's `__this` field.
NodePtr build_resume_fn(const Node& fd, std::string_view fn_name,
                          std::string_view frame_class_name) {
    const Node& src = fd;

    // Return type: void
    auto void_t = std::make_unique<Node>();
    void_t->kind = NodeKind::BuiltinType;
    void_t->keyword_id = KeywordId::Void;
    void_t->start_loc = src.start_loc;
    void_t->end_loc = src.end_loc;

    // Param: __CoroFrame_<fn>* __frame
    auto frame_class_ref = std::make_unique<Node>();
    frame_class_ref->kind = NodeKind::NameRef;
    frame_class_ref->text = frame_class_name;
    frame_class_ref->start_loc = src.start_loc;
    frame_class_ref->end_loc = src.end_loc;

    auto ptr_t = std::make_unique<Node>();
    ptr_t->kind = NodeKind::PointerType;
    ptr_t->start_loc = src.start_loc;
    ptr_t->end_loc = src.end_loc;
    ptr_t->children.push_back(std::move(frame_class_ref));

    auto frame_name = std::make_unique<Node>();
    frame_name->kind = NodeKind::NameRef;
    frame_name->text = "__frame";
    frame_name->start_loc = src.start_loc;
    frame_name->end_loc = src.end_loc;

    auto param = std::make_unique<Node>();
    param->kind = NodeKind::ParamDecl;
    param->start_loc = src.start_loc;
    param->end_loc = src.end_loc;
    param->children.push_back(std::move(ptr_t));
    param->children.push_back(std::move(frame_name));

    auto plist = std::make_unique<Node>();
    plist->kind = NodeKind::ParamList;
    plist->start_loc = src.start_loc;
    plist->end_loc = src.end_loc;
    plist->children.push_back(std::move(param));

    auto fn_name_node = std::make_unique<Node>();
    fn_name_node->kind = NodeKind::NameRef;
    fn_name_node->text = fn_name;
    fn_name_node->start_loc = src.start_loc;
    fn_name_node->end_loc = src.end_loc;

    auto body = std::make_unique<Node>();
    body->kind = NodeKind::Block;
    body->start_loc = src.start_loc;
    body->end_loc = src.end_loc;

    auto out = std::make_unique<Node>();
    out->kind = NodeKind::FuncDef;
    out->start_loc = src.start_loc;
    out->end_loc = src.end_loc;
    out->children.push_back(std::move(void_t));
    out->children.push_back(std::move(fn_name_node));
    out->children.push_back(std::move(plist));
    out->children.push_back(std::move(body));
    return out;
}

// #2973 — [dcl.fct.def.coroutine]/13: EVERY parameter of a coroutine is
// copied into the coroutine state, an unnamed one included (an
// `std::allocator_arg_t` tag is the usual way a promise constructor is
// handed an allocator, /5). The frame field, the ramp's copy and the
// promise's constructor argument are all keyed on the parameter's name,
// so an unnamed parameter of a function whose body is a coroutine is
// named here, before scopes are built: `__coro_param_<i>`, a reserved
// spelling distinct per position. Every function definition is visited
// — a function template's pattern included, so its instances inherit
// the name. #3148 — an unnamed function parameter PACK (`A...`) is named
// too: the promise constructor takes an lvalue of EVERY parameter copy
// (/5), and a named pack already expands to one copy per element.
void name_unnamed_coroutine_params(SymbolTable& st, Node& n) {
    for (NodePtr& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::FuncDef && c->children.size() >= 4
            && c->children[2] && c->children[2]->kind == NodeKind::ParamList
            && c->children[3] && body_has_co(*c->children[3])) {
            std::size_t index = 0;
            for (NodePtr& p : c->children[2]->children) {
                if (!p || p->kind != NodeKind::ParamDecl) continue;
                const std::size_t i = index++;
                if (p->children.empty() || !p->children[0]) continue;
                const std::string_view name =
                    st.intern("__coro_param_" + std::to_string(i));
                // An unnamed parameter WITH a default argument holds an
                // empty name slot: `(ParamDecl T (NameRef "") Default)`.
                if (p->children.size() >= 2 && p->children[1]
                    && p->children[1]->kind == NodeKind::NameRef) {
                    if (p->children[1]->text.empty()) p->children[1]->text = name;
                    continue;
                }
                // `R f(void)` — no parameter at all.
                if (c->children[2]->children.size() == 1
                    && p->children.size() == 1
                    && p->children[0]->kind == NodeKind::BuiltinType
                    && p->children[0]->keyword_id == KeywordId::Void)
                    continue;
                p->children.insert(p->children.begin() + 1, make_name_ref(name, *p));
            }
        }
        name_unnamed_coroutine_params(st, *c);
    }
}

// Walk root children, splicing a frame class + resume-fn pair right
// before any coroutine FuncDef. Lambdas and templates are skipped per
// Tier 2 scope. `owner_class` is the enclosing class name when
// `parent` is a ClassBody, empty at namespace/global scope.
void synth_walk(SymbolTable& st, Node& parent, std::string_view owner_class) {
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
        NodePtr& c = parent.children[i];
        if (!c) continue;
        // Recurse into namespaces — coroutines inside `namespace X { … }`
        // need their frame class hoisted to the same namespace.
        if (c->kind == NodeKind::NamespaceDecl) {
            // NamespaceDecl shape: (NameRef? , NamespaceBody)
            const bool named = !c->children.empty() && c->children[0]
                               && c->children[0]->kind == NodeKind::NameRef;
            traits_owner_path.push_back(named ? c->children[0]->text : std::string_view{});
            for (auto& nc : c->children) {
                if (nc && nc->kind == NodeKind::NamespaceBody) {
                    synth_walk(st, *nc, {});
                }
            }
            traits_owner_path.pop_back();
            continue;
        }
        // Recurse into class bodies — a member coroutine gets its
        // frame class + resume fn spliced as CLASS MEMBERS, not
        // hoisted out. `process_funcdef` looks both up through
        // `func_scope->parent`, which for a member function is the
        // class scope, so members are what it expects to find; and
        // keeping the resume fn a member is what lets the moved
        // user body still name `this` and sibling members.
        if (c->kind == NodeKind::ClassDecl) {
            std::string_view cls_name;
            for (auto& cc : c->children) {
                if (cc && cc->kind == NodeKind::NameRef) {
                    cls_name = cc->text;
                    break;
                }
            }
            // An unnamed class has no stable key to mangle the synth
            // names with — leave it to the existing Tier 2 skip.
            if (cls_name.empty()) continue;
            traits_owner_path.push_back(cls_name);
            for (auto& cc : c->children) {
                if (cc && cc->kind == NodeKind::ClassBody) {
                    synth_walk(st, *cc, cls_name);
                }
            }
            traits_owner_path.pop_back();
            continue;
        }
        // #1305 — a definition with decl-specifier keywords (`static`,
        // `inline`, `virtual`, …) is `DeclModifierList(TokenKw…, FuncDef)`:
        // its frame class and resume fn go in front of the wrapper, in
        // the same body. A STATIC member has no implicit object
        // ([class.static.mfct]/2): its frame has no `__this` and its
        // resume fn is static too, so `__cpplet_coro_resume` passes no
        // receiver (cps_interp.cpp `coro_resume_fn`).
        //
        // A FRIEND defined in the class is no member at all: it has no
        // implicit object either, so its frame and resume fn are made
        // as a static member's (the resume fn stays a member of the
        // class, whose scope the friend's body is in, [class.friend]/7).
        Node* fdef = c.get();
        bool is_static = false;
        if (c->kind == NodeKind::DeclModifierList && !c->children.empty()
            && c->children.back() && c->children.back()->kind == NodeKind::FuncDef) {
            for (const NodePtr& m : c->children)
                if (m && m->kind == NodeKind::TokenKw
                    && (m->keyword_id == KeywordId::Static
                        || (m->keyword_id == KeywordId::Friend && !owner_class.empty())))
                    is_static = true;
            fdef = c->children.back().get();
        }
        if (fdef->kind != NodeKind::FuncDef) continue;
        if (fdef->children.size() < 4) continue;
        const Node& body = *fdef->children[3];
        if (!body_has_co(body)) continue;
        // Skip if the function name isn't a plain NameRef — member
        // function out-of-line definitions etc. are Tier 2b — or a
        // member `operator()` (a coroutine lambda's closure, #738).
        const std::string_view fn_name = coroutine_name_of(*fdef);
        if (fn_name.empty()
            || (fdef->children[1]->kind != NodeKind::NameRef && owner_class.empty()))
            continue;
        const bool static_member = is_static && !owner_class.empty();
        // Key the synth names on <Owner>_<fn> for a member: the IR
        // module holds methods under their UNQUALIFIED name, so two
        // classes each with a `gen()` coroutine would otherwise both
        // synthesise `__gen_resume` and the interpreter's dispatcher
        // would pick whichever it saw first.
        //
        // #1305 — an overload of a name already keyed takes the first
        // free `_2`, `_3` … suffix (`synth_key_of`).
        const std::string base_key = coro_synth_key(owner_class, fn_name);
        std::string key = base_key;
        for (int n = 2; synth_keys_used.count(key); ++n)
            key = base_key + "_" + std::to_string(n);
        synth_keys_used.insert(key);
        synth_key_of[fdef] = key;
        std::string_view class_name = st.intern("__CoroFrame_" + key);
        std::string_view resume_fn_name = st.intern("__" + key + "_resume");
        NodePtr frame = build_frame_class(st, *fdef, class_name,
                                            *fdef->children[0],
                                            static_member ? std::string_view{}
                                                          : owner_class);
        NodePtr resume_fn = build_resume_fn(*fdef, resume_fn_name, class_name);
        if (static_member) {
            auto mods = make_node(NodeKind::DeclModifierList, *fdef);
            auto kw = make_node(NodeKind::TokenKw, *fdef);
            kw->keyword_id = KeywordId::Static;
            mods->children.push_back(std::move(kw));
            mods->children.push_back(std::move(resume_fn));
            resume_fn = std::move(mods);
        }
        // Splice `frame` then `resume_fn` into `parent.children`
        // BEFORE the FuncDef. Order matters: the frame class must be
        // visible to the resume function's parameter type, and the
        // resume function must precede the original FuncDef so the
        // ramp's call to it resolves cleanly.
        parent.children.insert(parent.children.begin() + i,
                                 std::move(resume_fn));
        parent.children.insert(parent.children.begin() + i,
                                 std::move(frame));
        i += 2;  // skip the freshly inserted frame + resume-fn
    }
}

}  // namespace

void synth_coroutine_frames(SymbolTable& st, Node& root) {
    synth_key_of.clear();
    synth_keys_used.clear();
    traits_promise_fns.clear();
    name_unnamed_coroutine_params(st, root);
    traits_specialisations.clear();
    collect_traits_specialisations(root);
    traits_owner_path.clear();
    if (!traits_specialisations.empty()) name_traits_in_templates(root);
    traits_before_scopes = true;
    synth_walk(st, root, {});
    traits_before_scopes = false;
}

// True when the function `fd`, whose scope is `fn`, is a member of a class
// that is neither static nor a friend defined there.
static bool has_enclosing_object(const Node& fd, const Scope& fn) {
    const Scope* cls = fn.parent;
    if (!cls || cls->kind != ScopeKind::Class || !cls->owning_decl) return false;
    for (const Declaration* d : cls->owning_decl->hidden_friends)
        if (d && d->ast_node == &fd) return false;
    const Declaration* m = nullptr;
    if (fd.children.size() > 1 && fd.children[1]
        && fd.children[1]->kind == NodeKind::QualifiedName) {
        m = fd.children[1]->resolved_decl;
        if (!m && !fd.children[1]->children.empty() && fd.children[1]->children.back())
            m = out_of_line_member_of(fd, *cls, fd.children[1]->children.back()->text);
    } else if (auto* hits = cls->find_direct(coroutine_name_of(fd))) {
        for (const Declaration* d : *hits)
            if (d->ast_node == &fd) m = d;
    }
    return !m || !static_member_fn(*m);
}

// The promise class of the coroutine the expression `co`, written in scope
// `at`, is in; null when it is not known, and inside the pass.
static const Declaration* enclosing_promise_class(SymbolTable& st, const Node& co,
                                                  const Scope* at) {
    if (coro_promise_cls || !at) return nullptr;
    const Scope* fn = at;
    while (fn && fn->kind != ScopeKind::Function) fn = fn->parent;
    const Node* fd = fn ? fn->ast_node : nullptr;
    if (!fd || fd->kind != NodeKind::FuncDef || fd->children.empty() || !fd->children[0])
        return nullptr;
    NodePtr promise_type = promise_type_via_traits(*fd);
    // An instance and an out-of-line member get their frame, and the
    // trait's promise with it, only after resolution.
    if (!promise_type && !traits_specialisations.empty()) {
        // In a template the parameter types that choose it are not known.
        for (const Scope* s = fn->parent; s; s = s->parent)
            if (s->kind == ScopeKind::TemplateParams
                || (s->kind == ScopeKind::Class && s->owning_decl && s->owning_decl->is_template))
                return nullptr;
        bool matches = false;
        promise_type = traits_promise_type(st, *fd, *fd->children[0],
                                           has_enclosing_object(*fd, *fn), &matches);
        if (!promise_type && matches) return nullptr;
    }
    if (!promise_type) {
        const Node* r = fd->children[0].get();
        while (r->kind == NodeKind::QualifiedType && !r->children.empty() && r->children[0])
            r = r->children[0].get();
        promise_type = make_node(NodeKind::QualifiedName, co);
        promise_type->children.push_back(deep_copy(*r));
        promise_type->children.push_back(make_name_ref(st.intern("promise_type"), co));
    }
    const Declaration* promise =
        resolve_promise_class(st, const_cast<Scope*>(fn), *promise_type);
    return promise && !promise->is_template && !promise->is_dependent ? promise : nullptr;
}

bool call_template_await_transform(SymbolTable& st, Node& co, const Scope* at) {
    if (co.children.empty() || !co.children[0] || is_await_transform_call(*co.children[0]))
        return false;
    const Declaration* promise = enclosing_promise_class(st, co, at);
    if (!promise) return false;
    bool any_template = false;
    for (const Declaration* f : class_functions(st, promise, "await_transform"))
        any_template = any_template || f->is_template;
    if (!any_template) return false;
    auto type = make_name_ref(promise->name, co);
    type->resolved_decl = const_cast<Declaration*>(promise);
    auto obj = make_node(NodeKind::NamedCast, co);
    obj->text = st.intern("static_cast");
    obj->keyword_id = KeywordId::StaticCast;
    obj->children.push_back(make_lvalue_ref_type(*type, co));
    obj->children.push_back(make_name_ref(st.intern("__cpplet_promise"), co));
    std::vector<NodePtr> args;
    args.push_back(std::move(co.children[0]));
    co.children[0] = make_call(make_member_access(std::move(obj), "await_transform", co),
                               std::move(args), co);
    return true;
}

NodePtr awaited_value_type(SymbolTable& st, const Node& co, const Scope* at,
                           const Declaration** resume) {
    // The pass itself asks through `awaited_type`.
    const Declaration* promise = enclosing_promise_class(st, co, at);
    if (!promise) return nullptr;
    const Scope* outer = coro_user_body_scope;
    coro_promise_cls = promise;
    coro_user_body_scope = at;
    NodePtr t = awaited_type(st, co, at, resume);
    coro_promise_cls = nullptr;
    coro_user_body_scope = outer;
    return t;
}

NodePtr promise_type_via_traits(const Node& fd) {
    auto it = traits_promise_fns.find(&fd);
    return it == traits_promise_fns.end() ? nullptr : deep_copy(*it->second);
}
