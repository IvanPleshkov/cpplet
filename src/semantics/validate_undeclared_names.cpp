#include "semantics/validate_undeclared_names.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>

namespace {

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;
    // Every name the translation unit declares anywhere, in any scope.
    // The second gate: a name is reported only when ordinary lookup
    // misses it AND nothing in the TU declares it under that spelling.
    // That makes the pass immune to the shapes whose declaring scope is
    // not on the lookup chain the AST suggests — template parameters of
    // a head the parser failed to attach to its declaration, closure
    // captures rewritten by `lower_lambdas`, members reached through an
    // instantiated base — at the cost of missing a typo that happens to
    // collide with an unrelated declaration elsewhere.
    std::unordered_set<std::string_view> all_names;

    DiagnosticLocation loc_of(const Node& n) const {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(n.start_loc.line);
        loc.column = static_cast<std::uint32_t>(n.start_loc.column);
        return loc;
    }

    // Does the translation unit declare `name` anywhere visible from
    // `from`? Ambiguity counts as "declared" — that is a different
    // diagnostic, not this one's business.
    bool declared(std::string_view name, Scope* from) const {
        if (name.empty()) return true;
        LookupRequest req;
        req.path.push_back(name);
        req.from_scope = from;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        return res.found_any() || res.is_ambiguous;
    }

    void report(const Node& n, Scope* s) {
        if (n.text.empty()) return;
        if (all_names.count(n.text) != 0) return;
        if (declared(n.text, s)) return;
        diag.error(loc_of(n), "use of undeclared identifier '"
                                  + std::string(n.text) + "'");
    }

    // The callee slot of `f(args)` written as a bare identifier. Same
    // two gates as `report`, plus one more: every compiler intrinsic is
    // spelled `__name` and is backed by no declaration anywhere
    // (`try_fold_intrinsic_call` bails on any name without the `__`
    // prefix, intrinsics.cpp), so reserved-identifier callees are the
    // one shape this pass must not claim is undeclared.
    void callee(const Node& n, Scope* s) {
        if (n.text.size() >= 2 && n.text[0] == '_' && n.text[1] == '_') return;
        report(n, s);
    }

    Scope* scope_in(Node& n, Scope* outer) const {
        Scope* s = st.scope_for(&n);
        return s ? s : outer;
    }

    Node* child(Node& n, std::size_t i) const {
        return i < n.children.size() ? n.children[i].get() : nullptr;
    }

    // ---- expressions -----------------------------------------------

    static bool is_expr_kind(NodeKind k) {
        switch (k) {
            case NodeKind::NameRef:
            case NodeKind::ParenExpr:
            case NodeKind::UnaryOp:
            case NodeKind::PostfixUnaryOp:
            case NodeKind::SizeofExpr:
            case NodeKind::NoexceptExpr:
            case NodeKind::ThrowExpr:
            case NodeKind::CoAwaitExpr:
            case NodeKind::CoYieldExpr:
            case NodeKind::DeleteExpr:
            case NodeKind::BinaryOp:
            case NodeKind::SubscriptExpr:
            case NodeKind::TernaryExpr:
            case NodeKind::CommaExpr:
            case NodeKind::ArgList:
            case NodeKind::InitList:
            case NodeKind::CallExpr:
            case NodeKind::MemberAccess:
            case NodeKind::CastExpr:
            case NodeKind::DesignatedInit:
                return true;
            default:
                return false;
        }
    }

    void expr(Node* n, Scope* s) {
        if (!n) return;
        Scope* inner = scope_in(*n, s);
        switch (n->kind) {
            case NodeKind::NameRef:
                report(*n, inner);
                return;
            // Single-operand shapes.
            case NodeKind::ParenExpr:
            case NodeKind::UnaryOp:
            case NodeKind::PostfixUnaryOp:
            case NodeKind::SizeofExpr:
            case NodeKind::NoexceptExpr:
            case NodeKind::ThrowExpr:
            case NodeKind::CoAwaitExpr:
            case NodeKind::CoYieldExpr:
            case NodeKind::DeleteExpr:
                expr(child(*n, 0), inner);
                return;
            // Every child is an operand.
            case NodeKind::BinaryOp:
            case NodeKind::SubscriptExpr:
            case NodeKind::TernaryExpr:
            case NodeKind::CommaExpr:
            case NodeKind::ArgList:
            case NodeKind::InitList:
                for (auto& c : n->children) expr(c.get(), inner);
                return;
            // Children = (callee, ArgList). A bare-NameRef callee is
            // checked through `callee` rather than `expr`: it has its own
            // exemption for compiler intrinsics, which no declaration
            // backs (#258).
            case NodeKind::CallExpr:
                if (Node* c0 = child(*n, 0)) {
                    if (c0->kind == NodeKind::NameRef) callee(*c0, inner);
                    else expr(c0, inner);
                }
                for (std::size_t i = 1; i < n->children.size(); ++i) {
                    expr(child(*n, i), inner);
                }
                return;
            // Children = (object Expr, NameRef member) — the member name
            // is looked up in the object's class, not here.
            case NodeKind::MemberAccess:
                expr(child(*n, 0), inner);
                return;
            // Children = (Type, Expr).
            case NodeKind::CastExpr:
                expr(child(*n, 1), inner);
                return;
            // Children = (NameRef field, Expr init).
            case NodeKind::DesignatedInit:
                expr(child(*n, 1), inner);
                return;
            // Literals, lambdas, `new`, template-ids, qualified names,
            // fold expressions, reflection, … — not modelled, not walked.
            default:
                return;
        }
    }

    // ---- statements ------------------------------------------------

    static bool is_stmt_kind(NodeKind k) {
        switch (k) {
            case NodeKind::Block:
            case NodeKind::ExprStmt:
            case NodeKind::ReturnStmt:
            case NodeKind::CoReturnStmt:
            case NodeKind::IfStmt:
            case NodeKind::WhileStmt:
            case NodeKind::DoStmt:
            case NodeKind::ForStmt:
            case NodeKind::RangeForStmt:
            case NodeKind::SwitchStmt:
            case NodeKind::CaseLabel:
            case NodeKind::LabelStmt:
            case NodeKind::TryStmt:
            case NodeKind::CatchClause:
            case NodeKind::VarDecl:
            case NodeKind::StructuredBindingDecl:
            case NodeKind::StaticAssertDecl:
            case NodeKind::ContractAssertStmt:
                return true;
            default:
                return false;
        }
    }

    // A slot that may hold either a statement or an expression (loop and
    // branch headers, block members).
    void any(Node* n, Scope* s) {
        if (!n) return;
        if (is_stmt_kind(n->kind)) stmt(*n, s);
        else if (is_expr_kind(n->kind)) expr(n, s);
    }

    void stmt(Node& n, Scope* s) {
        Scope* inner = scope_in(n, s);
        switch (n.kind) {
            case NodeKind::Block:
            case NodeKind::ExprStmt:
            case NodeKind::ReturnStmt:
            case NodeKind::CoReturnStmt:
            case NodeKind::IfStmt:
            case NodeKind::WhileStmt:
            case NodeKind::DoStmt:
            case NodeKind::ForStmt:
            case NodeKind::SwitchStmt:
            case NodeKind::CaseLabel:
            case NodeKind::TryStmt:
            case NodeKind::StaticAssertDecl:
            case NodeKind::ContractAssertStmt:
                for (auto& c : n.children) any(c.get(), inner);
                return;
            // Children = (Type, NameRef, range-Expr, body).
            case NodeKind::RangeForStmt:
                any(child(n, 2), inner);
                any(child(n, 3), inner);
                return;
            // Children = (NameRef label, Stmt).
            case NodeKind::LabelStmt:
                any(child(n, 1), inner);
                return;
            // Children = [ParamDecl,] Block — the handler's parameter
            // declares a name, it does not use one.
            case NodeKind::CatchClause:
                for (auto& c : n.children) {
                    if (c && c->kind == NodeKind::Block) any(c.get(), inner);
                }
                return;
            case NodeKind::VarDecl:
                var_decl(n, inner, /*check_type=*/true);
                return;
            // Children = (Type, BracketGroup(names), Init).
            case NodeKind::StructuredBindingDecl:
                any(child(n, 2), inner);
                return;
            default:
                return;
        }
    }

    // ---- declarations ----------------------------------------------

    // Children = (Type, NameRef[, Init]). The type slot is checked only
    // for an object declaration written with a bare identifier type;
    // every wrapped form (pointer, reference, array, template-id,
    // qualified) resolves elsewhere. `check_type` is false for data
    // members: std/chrono declares `string` members without including
    // <string>, which is genuinely ill-formed, but that is a std/ bug
    // and not this pass's to surface tonight.
    void var_decl(Node& n, Scope* s, bool check_type) {
        if (check_type) {
            if (Node* t = child(n, 0)) {
                if (t->kind == NodeKind::NameRef) report(*t, s);
            }
        }
        any(child(n, 2), s);
    }

    // Does this class introduce base classes? Members inherited from a
    // base — especially a dependent or instantiated one — are not
    // reliably visible to `lookup` at this point, so based classes are
    // skipped wholesale.
    static bool has_bases(const Node& cls) {
        for (const auto& c : cls.children) {
            if (c && (c->kind == NodeKind::BaseSpec
                      || c->kind == NodeKind::BaseSpecList)) {
                return true;
            }
        }
        return false;
    }

    void decl(Node& n, Scope* s, bool in_class) {
        Scope* inner = scope_in(n, s);
        switch (n.kind) {
            // Declaration containers.
            case NodeKind::NamespaceDecl:
            case NodeKind::NamespaceBody:
            case NodeKind::DeclModifierList:
                for (auto& c : n.children) {
                    if (c) decl(*c, inner, in_class);
                }
                return;
            case NodeKind::ClassBody:
                for (auto& c : n.children) {
                    if (c) decl(*c, inner, /*in_class=*/true);
                }
                return;
            case NodeKind::ClassDecl:
                if (has_bases(n)) return;
                for (auto& c : n.children) {
                    if (c && c->kind == NodeKind::ClassBody) {
                        decl(*c, inner, /*in_class=*/true);
                    }
                }
                return;
            // Children = (ReturnType, Name, ParamList[, Block|TryStmt]).
            case NodeKind::FuncDef:
                any(child(n, 3), inner);
                return;
            // Children = (NameRef, ParamList, [MemInitList], Block).
            case NodeKind::CtorDef:
            case NodeKind::DtorDef:
                for (auto& c : n.children) {
                    if (c && (c->kind == NodeKind::Block
                              || c->kind == NodeKind::TryStmt)) {
                        any(c.get(), inner);
                    }
                }
                return;
            case NodeKind::VarDecl:
            case NodeKind::FieldDecl:
                var_decl(n, inner, /*check_type=*/!in_class);
                return;
            case NodeKind::StaticAssertDecl:
                for (auto& c : n.children) any(c.get(), inner);
                return;
            // Templates, concepts, enums, aliases, using-declarations,
            // out-of-line definitions, orphaned parse debris — skipped.
            default:
                return;
        }
    }
};

}  // namespace

void validate_undeclared_names(SymbolTable& st, Diagnostics& diag,
                               Node& root) {
    Checker ck{st, diag, {}};
    for (const auto& d : st.all_decls()) {
        if (d && !d->name.empty()) ck.all_names.insert(d->name);
    }
    Scope* s = ck.scope_in(root, &st.root());
    for (auto& c : root.children) {
        if (c) ck.decl(*c, s, /*in_class=*/false);
    }
}
