#include "ir/lower.h"

#include "ir/ir.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <string>
#include <unordered_map>
#include <utility>

// Phase 3 — minimal lowering. Covers:
//   - Free functions at root or namespace scope
//   - Built-in scalar types: int / bool / char / float / double / void
//   - Local variables; references via fresh lookup
//   - Arithmetic / comparison / logical / bitwise binary ops
//   - Unary -, !, ~, prefix/postfix ++/--
//   - Assignment (=)
//   - if / else, while, for
//   - return, expr-statement
//   - Direct function calls (callee NameRef resolved by overload pass)
//
// Anything outside this surface produces an `IrKind::Placeholder`
// referring back to the source AST node. Backends fail gracefully
// when they reach one. This lets us extend coverage incrementally.

namespace ir {

namespace {

bool is_lvalue_kind(IrKind k) {
    switch (k) {
        case IrKind::VarRef:
        case IrKind::GlobalRef:
        case IrKind::FieldAccess:
            return true;
        case IrKind::UnaryOp:
            // Deref is the only lvalue-producing unary; check at the
            // wrap site rather than here (UnOp not visible without
            // the IrNode).
            return false;
        default:
            return false;
    }
}

class Lowerer {
public:
    Lowerer(SymbolTable& st, InstanceRegistry& reg)
        : st_(st), reg_(reg) {}

    std::unique_ptr<Module> lower(const Node& root) {
        module_ = std::make_unique<Module>();
        collect_top_level(root);
        lower_bodies();
        // Identify entry point if `main` is present.
        for (const auto& f : module_->functions) {
            if (f && f->name == "main") {
                module_->entry = f.get();
                break;
            }
        }
        return std::move(module_);
    }

private:
    // ----- Phase A: collect declarations -----

    void collect_top_level(const Node& n) {
        switch (n.kind) {
            case NodeKind::Root:
            case NodeKind::NamespaceBody:
                for (const auto& c : n.children) {
                    if (c) collect_top_level(*c);
                }
                return;
            case NodeKind::NamespaceDecl:
                // children: (NameRef, NamespaceBody)
                if (n.children.size() >= 2 && n.children[1]) {
                    collect_top_level(*n.children[1]);
                }
                return;
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
                collect_function(n);
                return;
            default:
                return;
        }
    }

    void collect_function(const Node& fn_ast) {
        if (fn_ast.children.size() < 3) return;
        const Node& ret_t = *fn_ast.children[0];
        const Node& name_n = *fn_ast.children[1];
        const Node& params_n = *fn_ast.children[2];
        if (name_n.kind != NodeKind::NameRef) return;     // operator/qual: defer

        auto fn = std::make_unique<Function>();
        fn->name = name_n.text;
        fn->return_type = lower_type(ret_t);
        fn->start_loc = fn_ast.start_loc;
        fn->ast_back = &fn_ast;

        // Parameters: each ParamDecl is (Type, NameRef). Store as
        // ir::Variable so VarRef can point to it. Order matches AST.
        if (params_n.kind == NodeKind::ParamList) {
            for (const auto& pd_ptr : params_n.children) {
                if (!pd_ptr || pd_ptr->kind != NodeKind::ParamDecl) continue;
                const Node& pd = *pd_ptr;
                if (pd.children.size() < 2) continue;
                auto v = std::make_unique<Variable>();
                v->name = pd.children[1]->text;
                v->type = lower_type(*pd.children[0]);
                v->start_loc = pd.start_loc;
                v->ast_back = &pd;
                // Map AST → ir for later body lowering.
                param_decl_map_.emplace(&pd, v.get());
                fn->params.push_back(std::move(v));
            }
        }

        // Register before lowering body so recursive calls resolve.
        // Map by Declaration so callees with resolved_decl can find us.
        fn_ast_to_ir_.emplace(&fn_ast, fn.get());
        // Track for body-lowering pass.
        pending_bodies_.push_back({fn.get(), &fn_ast});
        module_->functions.push_back(std::move(fn));
    }

    // ----- Phase B: lower bodies -----

    void lower_bodies() {
        for (const auto& job : pending_bodies_) {
            current_fn_ = job.fn;
            // Each body lowering starts with a fresh var map seeded by
            // the function's own params.
            var_map_.clear();
            const Node& fn_ast = *job.fn_ast;
            if (fn_ast.kind != NodeKind::FuncDef) continue; // decl-only
            if (fn_ast.children.size() < 4) continue;
            // Seed var_map for params: look up each ParamDecl's
            // Declaration so NameRef lookups during body-walking find
            // the corresponding ir::Variable.
            const Node& params_n = *fn_ast.children[2];
            for (const auto& pd_ptr : params_n.children) {
                if (!pd_ptr || pd_ptr->kind != NodeKind::ParamDecl) continue;
                if (auto it = param_decl_map_.find(pd_ptr.get());
                    it != param_decl_map_.end()) {
                    // Look up the Declaration for this ParamDecl. It
                    // was registered in the function's scope by
                    // build_scopes. We pre-cache via owning_scope of
                    // the variable's name in the function scope.
                    Scope* fn_scope = st_.scope_for(&fn_ast);
                    if (!fn_scope) continue;
                    if (pd_ptr->children.size() < 2) continue;
                    const auto* decls = fn_scope->find_direct(
                        pd_ptr->children[1]->text);
                    if (!decls) continue;
                    for (Declaration* d : *decls) {
                        if (d->ast_node == pd_ptr.get()) {
                            var_map_[d] = it->second;
                            break;
                        }
                    }
                }
            }
            // Body is the Block child (index 3, after Type/Name/ParamList).
            const Node& body_ast = *fn_ast.children[3];
            current_scope_ = st_.scope_for(&fn_ast);
            job.fn->body = lower_stmt(body_ast);
        }
    }

    // ----- Type lowering -----

    TypePtr lower_type(const Node& t) {
        auto& a = module_->types;
        switch (t.kind) {
            case NodeKind::BuiltinType:
                switch (t.keyword_id) {
                    case KeywordId::Void:   return a.void_t();
                    case KeywordId::Bool:   return a.bool_t();
                    case KeywordId::Int:    return a.int_t(32, true);
                    case KeywordId::Char:   return a.int_t(8, true);
                    case KeywordId::Float:  return a.float_t(32);
                    case KeywordId::Double: return a.float_t(64);
                    default:                return nullptr;
                }
            case NodeKind::PointerType:
                return t.children.empty()
                    ? nullptr
                    : a.pointer_to(lower_type(*t.children[0]));
            case NodeKind::ReferenceType:
                return t.children.empty()
                    ? nullptr
                    : a.reference_to(lower_type(*t.children[0]));
            default:
                return nullptr;
        }
    }

    // ----- Statement / expression lowering -----

    IrNodePtr lower_stmt(const Node& n) {
        Scope* saved = current_scope_;
        if (Scope* s = st_.scope_for(&n)) current_scope_ = s;

        IrNodePtr out;
        switch (n.kind) {
            case NodeKind::Block:        out = lower_block(n); break;
            case NodeKind::IfStmt:       out = lower_if(n); break;
            case NodeKind::WhileStmt:    out = lower_while(n); break;
            case NodeKind::ForStmt:      out = lower_for(n); break;
            case NodeKind::ReturnStmt:   out = lower_return(n); break;
            case NodeKind::ExprStmt:     out = lower_expr_stmt(n); break;
            case NodeKind::VarDecl:      out = lower_var_decl(n); break;
            default:
                out = placeholder(n, "unsupported statement kind");
                break;
        }

        current_scope_ = saved;
        return out;
    }

    IrNodePtr lower_block(const Node& n) {
        auto out = make_node(IrKind::Block, n);
        for (const auto& c : n.children) {
            if (c) out->children.push_back(lower_stmt(*c));
        }
        return out;
    }

    IrNodePtr lower_if(const Node& n) {
        if (n.children.size() < 2) return placeholder(n, "if missing cond/then");
        auto out = make_node(IrKind::If, n);
        out->children.push_back(to_rvalue(lower_expr(*n.children[0])));
        out->children.push_back(lower_stmt(*n.children[1]));
        if (n.children.size() >= 3 && n.children[2]) {
            out->children.push_back(lower_stmt(*n.children[2]));
        }
        return out;
    }

    IrNodePtr lower_while(const Node& n) {
        if (n.children.size() < 2) return placeholder(n, "while missing parts");
        auto out = make_node(IrKind::While, n);
        out->children.push_back(to_rvalue(lower_expr(*n.children[0])));
        out->children.push_back(lower_stmt(*n.children[1]));
        return out;
    }

    IrNodePtr lower_for(const Node& n) {
        if (n.children.size() < 4) return placeholder(n, "for missing parts");
        auto out = make_node(IrKind::For, n);
        // init can be VarDecl, ExprStmt, or empty
        out->children.push_back(lower_for_init(*n.children[0]));
        // cond is wrapped in ExprStmt by the parser; unwrap it.
        const Node& cond_ast = *n.children[1];
        const Node* cond_expr = &cond_ast;
        if (cond_ast.kind == NodeKind::ExprStmt && !cond_ast.children.empty()) {
            cond_expr = cond_ast.children[0].get();
        }
        out->children.push_back(to_rvalue(lower_expr(*cond_expr)));
        out->children.push_back(to_rvalue(lower_expr(*n.children[2])));
        out->children.push_back(lower_stmt(*n.children[3]));
        return out;
    }

    IrNodePtr lower_for_init(const Node& n) {
        if (n.kind == NodeKind::VarDecl) return lower_var_decl(n);
        if (n.kind == NodeKind::ExprStmt) return lower_expr_stmt(n);
        // Empty init slot: just emit a no-op Block.
        return make_node(IrKind::Block, n);
    }

    IrNodePtr lower_return(const Node& n) {
        auto out = make_node(IrKind::Return, n);
        if (!n.children.empty() && n.children[0]) {
            out->children.push_back(to_rvalue(lower_expr(*n.children[0])));
        }
        return out;
    }

    IrNodePtr lower_expr_stmt(const Node& n) {
        auto out = make_node(IrKind::ExprStmt, n);
        if (!n.children.empty() && n.children[0]) {
            // The wrapped expression may itself be an lvalue
            // (`x;`) — but as a statement we don't care about its
            // value; pass through without rvalue conversion.
            out->children.push_back(lower_expr(*n.children[0]));
        }
        return out;
    }

    IrNodePtr lower_var_decl(const Node& n) {
        // VarDecl shape: (Type, NameRef, init?)
        if (n.children.size() < 2) {
            return placeholder(n, "var-decl missing parts");
        }
        const Node& name_n = *n.children[1];
        if (name_n.kind != NodeKind::NameRef) {
            return placeholder(n, "var-decl name not NameRef");
        }
        auto v = std::make_unique<Variable>();
        v->name = name_n.text;
        v->type = lower_type(*n.children[0]);
        v->start_loc = n.start_loc;
        v->ast_back = &n;
        Variable* v_ptr = v.get();
        current_fn_->locals.push_back(std::move(v));

        // Bind to its Declaration so subsequent NameRef lookups find
        // this Variable.
        if (current_scope_) {
            const auto* decls = current_scope_->find_direct(name_n.text);
            if (decls) {
                for (Declaration* d : *decls) {
                    if (d->ast_node == &n) {
                        var_map_[d] = v_ptr;
                        break;
                    }
                }
            }
        }

        auto out = make_node(IrKind::VarDecl, n);
        out->var_ref = v_ptr;
        if (n.children.size() >= 3 && n.children[2]) {
            out->children.push_back(to_rvalue(lower_expr(*n.children[2])));
        }
        return out;
    }

    IrNodePtr lower_expr(const Node& n) {
        switch (n.kind) {
            case NodeKind::IntegerLit: {
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = n.int_value;
                out->type = module_->types.int_t(32, true);
                return out;
            }
            case NodeKind::BoolLit: {
                auto out = make_node(IrKind::BoolConst, n);
                out->bool_value = (n.int_value != 0);
                out->type = module_->types.bool_t();
                return out;
            }
            case NodeKind::FloatLit: {
                auto out = make_node(IrKind::FloatConst, n);
                out->float_value = n.float_value;
                out->type = module_->types.float_t(64);
                return out;
            }
            case NodeKind::NameRef:
                return lower_name_ref(n);
            case NodeKind::BinaryOp:
                return lower_binary_op(n);
            case NodeKind::UnaryOp:
            case NodeKind::PostfixUnaryOp:
                return lower_unary_op(n);
            case NodeKind::CallExpr:
                return lower_call_expr(n);
            case NodeKind::ParenExpr:
                if (!n.children.empty() && n.children[0]) {
                    return lower_expr(*n.children[0]);
                }
                return placeholder(n, "empty paren-expr");
            default:
                return placeholder(n, "unsupported expression kind");
        }
    }

    IrNodePtr lower_name_ref(const Node& n) {
        // Variable / parameter reference. We always re-lookup (the
        // overload resolver only tags callees with resolved_decl;
        // value-context NameRefs are untagged).
        if (current_scope_) {
            LookupRequest req;
            req.path = {n.text};
            req.from_scope = current_scope_;
            req.kind = LookupKind::Ordinary;
            LookupResult res = lookup(st_, req);
            if (res.candidates.size() == 1) {
                const Declaration* d = res.candidates.front();
                if (d->kind == DeclKind::Variable) {
                    auto it = var_map_.find(d);
                    if (it != var_map_.end()) {
                        auto out = make_node(IrKind::VarRef, n);
                        out->var_ref = it->second;
                        out->type = it->second->type;
                        return out;
                    }
                }
            }
        }
        return placeholder(n, "unresolved name");
    }

    IrNodePtr lower_binary_op(const Node& n) {
        if (n.children.size() < 2) {
            return placeholder(n, "binary-op missing operands");
        }
        // Assignment is its own IR kind (lvalue target, no BinOp tag).
        if (n.punct_id == PunctuatorId::Assign) {
            auto out = make_node(IrKind::Assign, n);
            // Left stays as lvalue, right gets lvalue-to-rvalue if
            // needed.
            out->children.push_back(lower_expr(*n.children[0]));
            out->children.push_back(to_rvalue(lower_expr(*n.children[1])));
            // Assign expression in C++ yields the left operand's
            // type (as an lvalue). For now, mirror the lhs type.
            if (out->children[0]) out->type = out->children[0]->type;
            return out;
        }
        BinOp op;
        if (!map_bin_op(n.punct_id, op)) {
            return placeholder(n, "binary-op operator not yet lowered");
        }
        auto out = make_node(IrKind::BinaryOp, n);
        out->bin_op = op;
        out->children.push_back(to_rvalue(lower_expr(*n.children[0])));
        out->children.push_back(to_rvalue(lower_expr(*n.children[1])));
        // Result type: bool for comparisons / logical, else lhs type.
        switch (op) {
            case BinOp::Lt: case BinOp::Le: case BinOp::Gt: case BinOp::Ge:
            case BinOp::Eq: case BinOp::Ne:
            case BinOp::LogicalAnd: case BinOp::LogicalOr:
                out->type = module_->types.bool_t();
                break;
            default:
                if (out->children[0]) out->type = out->children[0]->type;
                break;
        }
        return out;
    }

    IrNodePtr lower_unary_op(const Node& n) {
        if (n.children.empty()) {
            return placeholder(n, "unary-op missing operand");
        }
        UnOp op;
        if (!map_un_op(n.punct_id, n.kind == NodeKind::PostfixUnaryOp, op)) {
            return placeholder(n, "unary-op operator not yet lowered");
        }
        auto out = make_node(IrKind::UnaryOp, n);
        out->un_op = op;
        // Inc/dec / addr-of expect an lvalue; others get rvalue
        // conversion.
        const bool needs_lvalue = (op == UnOp::PreInc || op == UnOp::PreDec
                                    || op == UnOp::PostInc || op == UnOp::PostDec
                                    || op == UnOp::AddrOf);
        IrNodePtr operand = lower_expr(*n.children[0]);
        if (!needs_lvalue) operand = to_rvalue(std::move(operand));
        if (operand) out->type = operand->type;
        out->children.push_back(std::move(operand));
        return out;
    }

    IrNodePtr lower_call_expr(const Node& n) {
        if (n.children.size() < 2) {
            return placeholder(n, "call-expr missing parts");
        }
        const Node& callee = *n.children[0];
        // Phase 3: only direct calls via a NameRef callee whose
        // overload-resolved Declaration maps to a Function we
        // collected.
        Function* target = nullptr;
        if (callee.kind == NodeKind::NameRef && callee.resolved_decl
            && callee.resolved_decl->ast_node) {
            auto it = fn_ast_to_ir_.find(callee.resolved_decl->ast_node);
            if (it != fn_ast_to_ir_.end()) target = it->second;
        }
        if (!target) {
            return placeholder(n, "call target unresolved");
        }
        auto out = make_node(IrKind::Call, n);
        out->callee = target;
        out->type = target->return_type;
        // Walk ArgList.
        const Node& args = *n.children[1];
        if (args.kind == NodeKind::ArgList) {
            for (const auto& a : args.children) {
                if (a) out->children.push_back(to_rvalue(lower_expr(*a)));
            }
        }
        return out;
    }

    // ----- Helpers -----

    IrNodePtr make_node(IrKind k, const Node& src) {
        auto n = std::make_unique<IrNode>();
        n->kind = k;
        n->start_loc = src.start_loc;
        n->ast_back = &src;
        return n;
    }

    IrNodePtr placeholder(const Node& src, std::string_view reason) {
        auto n = make_node(IrKind::Placeholder, src);
        // The reason string lives for the lifetime of the IR — store
        // in the module's string pool (intern via SymbolTable for now,
        // keeps lifetime aligned with everything else).
        n->placeholder_reason = st_.intern(std::string(reason));
        return n;
    }

    IrNodePtr to_rvalue(IrNodePtr expr) {
        if (!expr) return expr;
        const bool is_lvalue = is_lvalue_kind(expr->kind)
                              || (expr->kind == IrKind::UnaryOp
                                   && expr->un_op == UnOp::Deref);
        if (!is_lvalue) return expr;
        auto wrap = std::make_unique<IrNode>();
        wrap->kind = IrKind::LValueToRValue;
        wrap->start_loc = expr->start_loc;
        wrap->ast_back = expr->ast_back;
        wrap->type = expr->type;     // value type matches lvalue type
        wrap->children.push_back(std::move(expr));
        return wrap;
    }

    static bool map_bin_op(PunctuatorId p, BinOp& out) {
        switch (p) {
            case PunctuatorId::Plus:           out = BinOp::Add; return true;
            case PunctuatorId::Minus:          out = BinOp::Sub; return true;
            case PunctuatorId::Star:           out = BinOp::Mul; return true;
            case PunctuatorId::Slash:          out = BinOp::Div; return true;
            case PunctuatorId::Percent:        out = BinOp::Mod; return true;
            case PunctuatorId::Less:           out = BinOp::Lt; return true;
            case PunctuatorId::LessEqual:      out = BinOp::Le; return true;
            case PunctuatorId::Greater:        out = BinOp::Gt; return true;
            case PunctuatorId::GreaterEqual:   out = BinOp::Ge; return true;
            case PunctuatorId::Equal:          out = BinOp::Eq; return true;
            case PunctuatorId::NotEqual:       out = BinOp::Ne; return true;
            case PunctuatorId::LogicalAnd:     out = BinOp::LogicalAnd; return true;
            case PunctuatorId::LogicalOr:      out = BinOp::LogicalOr; return true;
            case PunctuatorId::Amp:            out = BinOp::BitAnd; return true;
            case PunctuatorId::Pipe:           out = BinOp::BitOr; return true;
            case PunctuatorId::Caret:          out = BinOp::BitXor; return true;
            case PunctuatorId::LeftShift:      out = BinOp::BitShl; return true;
            case PunctuatorId::RightShift:     out = BinOp::BitShr; return true;
            default: return false;
        }
    }

    static bool map_un_op(PunctuatorId p, bool postfix, UnOp& out) {
        switch (p) {
            case PunctuatorId::Minus:      out = UnOp::Neg; return true;
            case PunctuatorId::LogicalNot: out = UnOp::LogicalNot; return true;
            case PunctuatorId::Tilde:      out = UnOp::BitNot; return true;
            case PunctuatorId::Amp:        out = UnOp::AddrOf; return true;
            case PunctuatorId::Star:       out = UnOp::Deref; return true;
            case PunctuatorId::PlusPlus:
                out = postfix ? UnOp::PostInc : UnOp::PreInc; return true;
            case PunctuatorId::MinusMinus:
                out = postfix ? UnOp::PostDec : UnOp::PreDec; return true;
            default: return false;
        }
    }

    // ----- State -----

    SymbolTable& st_;
    InstanceRegistry& reg_;
    std::unique_ptr<Module> module_;
    Function* current_fn_ = nullptr;
    Scope* current_scope_ = nullptr;
    // ParamDecl AST → corresponding ir::Variable. Populated during
    // collect_function, drained in lower_bodies.
    std::unordered_map<const Node*, Variable*> param_decl_map_;
    // Function-decl AST → ir::Function. Used to resolve callees.
    std::unordered_map<const Node*, Function*> fn_ast_to_ir_;
    // Per-function: Variable Declaration → ir::Variable. Reset
    // before each function-body lowering.
    std::unordered_map<const Declaration*, Variable*> var_map_;
    struct BodyJob { Function* fn; const Node* fn_ast; };
    std::vector<BodyJob> pending_bodies_;
};

}  // namespace

std::unique_ptr<Module> lower_to_ir(const Node& root,
                                     SymbolTable& st,
                                     InstanceRegistry& reg) {
    Lowerer L(st, reg);
    return L.lower(root);
}

}  // namespace ir
