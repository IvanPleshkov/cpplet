#include "semantics/lower_coroutines.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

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

// Replace `co_yield E` (a CoYieldExpr child of an ExprStmt) with
// `co_await __frame->promise.yield_value(E);`. Returns the new
// ExprStmt node. The caller swaps it for the original slot.
NodePtr rewrite_co_yield_stmt(Node& cy, Declaration* frame_decl) {
    if (cy.children.empty()) return nullptr;
    NodePtr arg = std::move(cy.children[0]);
    std::vector<NodePtr> args;
    args.push_back(std::move(arg));
    auto yield_call = make_call(
        make_member_access(promise_ref(frame_decl, cy),
                            "yield_value", cy),
        std::move(args), cy);
    auto co_await = make_node(NodeKind::CoAwaitExpr, cy);
    co_await->children.push_back(std::move(yield_call));
    return make_expr_stmt(std::move(co_await), cy);
}

// Replace `co_await E` (a CoAwaitExpr child of an ExprStmt) with
// `E.await_resume();`. Tier 1 elides `await_ready()` since we assume
// the awaiter always reports ready — `suspend_never` is the only
// shape this path supports until Tier 2 lands the state machine.
// E's prvalue gets materialised by the standard `lower_member_access`
// path on the resulting CallExpr, so a single evaluation is
// guaranteed (yield_value side effects fire exactly once).
NodePtr rewrite_co_await_stmt(Node& cw, SymbolTable& /*st*/,
                                int /*unique_id*/) {
    if (cw.children.empty()) return nullptr;
    return make_method_call_stmt(std::move(cw.children[0]),
                                   "await_resume", {}, cw);
}

// Replace `co_return [E];` (CoReturnStmt) with a Block:
//   { __frame->promise.return_void(); goto __coro_final; }
// or with the operand-bearing variant.
NodePtr rewrite_co_return(Node& cr, Declaration* frame_decl,
                            std::string_view final_label) {
    auto block = make_block(cr);
    if (cr.children.empty()) {
        // `co_return;`
        block->children.push_back(make_method_call_stmt(
            promise_ref(frame_decl, cr), "return_void", {}, cr));
    } else {
        // `co_return E;`
        std::vector<NodePtr> args;
        args.push_back(std::move(cr.children[0]));
        block->children.push_back(make_expr_stmt(make_call(
            make_member_access(promise_ref(frame_decl, cr),
                                "return_value", cr),
            std::move(args), cr), cr));
    }
    block->children.push_back(make_goto_stmt(final_label, cr));
    return block;
}

// Co-await counter local to a function. Different function bodies
// independently number their `__co_a_*` temps.
int co_await_counter = 0;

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

        if (c.kind == NodeKind::ExprStmt
            && !c.children.empty()
            && c.children[0]->kind == NodeKind::CoYieldExpr) {
            NodePtr rep = rewrite_co_yield_stmt(*c.children[0], frame_decl);
            if (rep) {
                node.children[i] = std::move(rep);
                // Re-process the new node — its CoAwaitExpr inside an
                // ExprStmt needs its own rewrite next iteration.
                --i;
                continue;
            }
        }

        if (c.kind == NodeKind::ExprStmt
            && !c.children.empty()
            && c.children[0]->kind == NodeKind::CoAwaitExpr) {
            NodePtr rep = rewrite_co_await_stmt(
                *c.children[0], st, co_await_counter++);
            if (rep) {
                node.children[i] = std::move(rep);
                continue;
            }
        }

        if (c.kind == NodeKind::CoReturnStmt) {
            NodePtr rep = rewrite_co_return(c, frame_decl, final_label);
            if (rep) {
                node.children[i] = std::move(rep);
                continue;
            }
        }

        rewrite_co_constructs(c, frame_decl, final_label, st);
    }
}

// Build the prologue + (rewritten user body) + epilogue Block that
// replaces the FuncDef's original body Block. Tier 2: the promise
// lives on a heap-allocated `__CoroFrame_<fn>` frame so its lifetime
// extends past the ramp's return — necessary for `from_promise` and
// for the future state-machine suspension.
//
//   __CoroFrame_<fn>* __frame = new __CoroFrame_<fn>;
//   __frame->state = 0;
//   R __ret = __frame->promise.get_return_object();
//   __frame->promise.initial_suspend().await_resume();
//   <user body, rewritten — co_yield / co_await / co_return route
//    through __frame->promise>
// __coro_final: {}
//   __frame->promise.final_suspend().await_resume();
//   return __ret;
NodePtr build_coroutine_body(Node& fd, NodePtr user_body,
                                SymbolTable& st, Scope* func_scope,
                                Declaration*& frame_out,
                                Declaration*& ret_out) {
    const Node& src = fd;
    const Node& return_type_ast = *fd.children[0];
    Declaration* fn_decl = nullptr;
    if (auto* hits = func_scope && func_scope->parent
            ? func_scope->parent->find_direct(fd.children[1]->text)
            : nullptr) {
        for (Declaration* d : *hits) {
            if (d->ast_node == &fd) { fn_decl = d; break; }
        }
    }
    if (!fn_decl || !fn_decl->promise_type_node) return user_body;
    if (fd.children[1]->kind != NodeKind::NameRef) return user_body;

    // Frame class name from the synth-frames pre-scope pass.
    std::string frame_class_raw =
        "__CoroFrame_" + std::string(fd.children[1]->text);
    std::string_view frame_class_name = st.intern(frame_class_raw);

    auto return_type_clone = deep_copy(return_type_ast);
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
    frame_out = register_local(st, func_scope,
                                  st.intern("__frame"), frame_var_ref);

    // 2. __frame->state = 0;
    {
        auto assign = make_node(NodeKind::BinaryOp, src);
        assign->punct_id = PunctuatorId::Equal;
        assign->children.push_back(
            make_arrow_access(frame_ref(frame_out, src), "state", src));
        auto zero = make_node(NodeKind::IntegerLit, src);
        zero->int_value = 0;
        assign->children.push_back(std::move(zero));
        out->children.push_back(make_expr_stmt(std::move(assign), src));
    }

    // 3. R __ret = __frame->promise.get_return_object();
    auto ret_init = make_call(
        make_member_access(promise_ref(frame_out, src),
                            "get_return_object", src),
        {}, src);
    auto ret_var = make_var_decl(std::move(return_type_clone),
                                   st.intern("__ret"),
                                   std::move(ret_init), src);
    Node& ret_var_ref = *ret_var;
    out->children.push_back(std::move(ret_var));
    ret_out = register_local(st, func_scope, st.intern("__ret"),
                                ret_var_ref);

    // 4. __frame->promise.initial_suspend().await_resume();
    out->children.push_back(make_method_call_stmt(
        make_call(make_member_access(promise_ref(frame_out, src),
                                       "initial_suspend", src),
                   {}, src),
        "await_resume", {}, src));

    // 5. user body (rewritten in-place by the caller).
    out->children.push_back(std::move(user_body));

    // 6. __coro_final: {}
    std::string_view final_label = st.intern("__coro_final");
    out->children.push_back(make_label_stmt(final_label, nullptr, src));

    // 7. __frame->promise.final_suspend().await_resume();
    out->children.push_back(make_method_call_stmt(
        make_call(make_member_access(promise_ref(frame_out, src),
                                       "final_suspend", src),
                   {}, src),
        "await_resume", {}, src));

    // 8. return __ret;
    auto ret_ref = make_name_ref(ret_out->name, src);
    ret_ref->resolved_decl = ret_out;
    out->children.push_back(make_return_stmt(std::move(ret_ref), src));

    return out;
}

void process_funcdef(SymbolTable& st, Node& fd, Diagnostics& diag) {
    if (fd.children.size() < 4) return;
    Scope* func_scope = st.scope_for(&fd);
    if (!func_scope || !func_scope->parent) return;
    Declaration* fn_decl = nullptr;
    if (fd.children[1]->kind == NodeKind::NameRef) {
        if (auto* hits = func_scope->parent->find_direct(
                fd.children[1]->text)) {
            for (Declaration* d : *hits) {
                if (d->ast_node == &fd) { fn_decl = d; break; }
            }
        }
    }
    if (!fn_decl || !fn_decl->is_coroutine) return;
    if (!fn_decl->promise_type_node) {
        DiagnosticLocation loc;
        loc.line = fd.start_loc.line;
        loc.column = fd.start_loc.column;
        diag.error(loc, "coroutine return type has no nested 'promise_type' "
                          "(needed to lower the body)");
        return;
    }

    // Rewrite co_* in the original body first, then wrap with the
    // prologue/epilogue scaffolding.
    NodePtr user_body = std::move(fd.children[3]);
    std::string_view final_label = st.intern("__coro_final");
    co_await_counter = 0;

    // Frame decl is registered inside `build_coroutine_body`. We
    // need it for the rewrites — do a two-pass: scaffold first
    // (registers __frame), then rewrite the inner block.
    Declaration* frame_decl = nullptr;
    Declaration* ret_decl = nullptr;
    NodePtr wrapped = build_coroutine_body(fd, std::move(user_body),
                                            st, func_scope,
                                            frame_decl, ret_decl);
    if (!frame_decl) return;

    // The user body is now at wrapped->children[4] (after frame
    // alloc, state init, ret-var init, initial_suspend). Rewrite
    // co_* in place inside that subtree.
    rewrite_co_constructs(*wrapped->children[4], frame_decl,
                           final_label, st);

    fd.children[3] = std::move(wrapped);
    fn_decl->is_coroutine = false;  // rewrite consumed it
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
    walk(st, root, diag);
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
//       int state;
//       R::promise_type promise;
//   };
//
// The fields are plain `VarDecl(Type, NameRef)` shapes — the
// scope-builder's ClassBody walker registers them as members
// uniformly with user-written fields.
NodePtr build_frame_class(const Node& fd, std::string_view class_name,
                            const Node& return_type) {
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

    // int state;
    auto int_t = std::make_unique<Node>();
    int_t->kind = NodeKind::BuiltinType;
    int_t->keyword_id = KeywordId::Int;
    int_t->start_loc = src.start_loc;
    int_t->end_loc = src.end_loc;
    body->children.push_back(make_field(std::move(int_t), "state"));

    // R::promise_type promise;
    body->children.push_back(
        make_field(make_promise_type_ref(return_type), "promise"));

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

// Walk root children, splicing a frame class right before any
// coroutine FuncDef. Returns the in-order modifications. Member
// functions / lambdas / templates are skipped per Tier 2 scope.
void synth_walk(SymbolTable& st, Node& parent) {
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
        NodePtr& c = parent.children[i];
        if (!c) continue;
        // Recurse into namespaces — coroutines inside `namespace X { … }`
        // need their frame class hoisted to the same namespace.
        if (c->kind == NodeKind::NamespaceDecl) {
            // NamespaceDecl shape: (NameRef? , NamespaceBody)
            for (auto& nc : c->children) {
                if (nc && nc->kind == NodeKind::NamespaceBody) {
                    synth_walk(st, *nc);
                }
            }
            continue;
        }
        if (c->kind != NodeKind::FuncDef) continue;
        if (c->children.size() < 4) continue;
        const Node& body = *c->children[3];
        if (!body_has_co(body)) continue;
        // Skip if the function name isn't a plain NameRef — member
        // function out-of-line definitions etc. are Tier 2b.
        if (c->children[1]->kind != NodeKind::NameRef) continue;
        std::string class_raw =
            "__CoroFrame_" + std::string(c->children[1]->text);
        std::string_view class_name = st.intern(class_raw);
        NodePtr frame = build_frame_class(*c, class_name,
                                            *c->children[0]);
        // Splice `frame` into `parent.children` BEFORE the FuncDef.
        parent.children.insert(parent.children.begin() + i,
                                 std::move(frame));
        ++i;  // skip the freshly inserted frame
    }
}

}  // namespace

void synth_coroutine_frames(SymbolTable& st, Node& root) {
    synth_walk(st, root);
}
