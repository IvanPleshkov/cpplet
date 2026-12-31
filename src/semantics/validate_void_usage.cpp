#include "semantics/validate_void_usage.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

// `void` spelled bare. `void*` parses as PointerType(BuiltinType void)
// and is therefore *not* void-typed — the PointerType wrapper keeps
// this predicate honest without an extra guard.
bool is_void_type(const Node* t) {
    return t != nullptr
        && t->kind == NodeKind::BuiltinType
        && t->keyword_id == KeywordId::Void;
}

// A builtin type that is definitely neither `void` nor a placeholder
// (`auto` / `decltype(auto)`), i.e. one whose value can never be void.
bool is_concrete_non_void_builtin(const Node* t) {
    return t != nullptr
        && t->kind == NodeKind::BuiltinType
        && t->keyword_id != KeywordId::Void
        && t->keyword_id != KeywordId::Auto;
}

// Best-effort spelling for a declared type, for diagnostic text only.
std::string spell_type(const Node* t) {
    if (!t) return "<type>";
    switch (t->kind) {
        case NodeKind::BuiltinType:
            return std::string(keyword_spelling(t->keyword_id));
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
            return t->text.empty() ? std::string("<type>")
                                   : std::string(t->text);
        default:
            return "<type>";
    }
}

// Strip parentheses so `return (5);` reads like `return 5;`.
using ast_helpers::peel_parens;   // #1052 D1 — one definition

// The return-type slot of a function definition/declaration node.
// FuncDef/FuncDecl children are (ReturnType, Name, ParamList[, Block]).
const Node* declared_return_type(const Node& fn) {
    if (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) {
        return nullptr;
    }
    if (fn.children.empty()) return nullptr;
    return fn.children[0].get();
}

// Resolve an unqualified/qualified name to the single non-template
// function declaration it denotes. Returns null for overload sets,
// templates, dependent contexts and anything the symbol table cannot
// pin down — the callers treat "null" as "stay silent".
const Declaration* sole_function_decl(const Node& name, Scope* from,
                                       const SymbolTable& st) {
    std::vector<std::string_view> path;
    if (name.kind == NodeKind::NameRef) {
        if (name.text.empty()) return nullptr;
        path.push_back(name.text);
    } else if (name.kind == NodeKind::QualifiedName) {
        for (const auto& c : name.children) {
            if (!c || c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = from;
    req.kind = LookupKind::Ordinary;
    apply_global_qualifier(st, name, req);
    LookupResult res = lookup_declared_before(st, req, name.tu_order);   // #2612
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    const Declaration* found = nullptr;
    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Function) return nullptr;  // mixed result
        if (found) return nullptr;                          // overload set
        found = d;
    }
    if (!found) return nullptr;
    if (found->is_template || found->is_dependent) return nullptr;
    if (!found->ast_node) return nullptr;
    if (found->ast_node->kind != NodeKind::FuncDef
        && found->ast_node->kind != NodeKind::FuncDecl) {
        return nullptr;
    }
    return found;
}

// Does `e` provably have a non-void type? Everything this returns
// false for — calls we cannot resolve, casts, dependent names,
// operators, `co_await`, ... — is left alone on purpose.
bool definitely_non_void(const Node* e, Scope* from, const SymbolTable& st) {
    e = peel_parens(e);
    if (!e) return false;
    switch (e->kind) {
        // A value literal is never void.
        case NodeKind::IntegerLit:
        case NodeKind::FloatLit:
        case NodeKind::CharLit:
        case NodeKind::StringLit:
        case NodeKind::BoolLit:
        case NodeKind::NullPtrLit:
            return true;
        // A name that denotes an *object*: objects cannot have type
        // void, so this holds even inside a template.
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            std::vector<std::string_view> path;
            if (e->kind == NodeKind::NameRef) {
                if (e->text.empty()) return false;
                path.push_back(e->text);
            } else {
                for (const auto& c : e->children) {
                    if (!c || c->kind != NodeKind::NameRef) return false;
                    path.push_back(c->text);
                }
            }
            LookupRequest req;
            req.path = std::move(path);
            req.from_scope = from;
            req.kind = LookupKind::Ordinary;
            apply_global_qualifier(st, *e, req);
            LookupResult res = lookup_declared_before(st, req, e->tu_order);   // #2612
            if (!res.found_any() || res.is_ambiguous) return false;
            for (const Declaration* d : res.candidates) {
                if (d->kind != DeclKind::Variable) return false;
            }
            return true;
        }
        // A call whose callee resolves to exactly one ordinary
        // function with a concrete non-void builtin return type.
        case NodeKind::CallExpr: {
            if (e->children.empty() || !e->children[0]) return false;
            const Declaration* fd =
                sole_function_decl(*e->children[0], from, st);
            if (!fd) return false;
            return is_concrete_non_void_builtin(
                declared_return_type(*fd->ast_node));
        }
        default:
            return false;
    }
}

// `f()` where `f` is a single non-template function declared `void`.
bool is_void_call(const Node* e, Scope* from, const SymbolTable& st) {
    e = peel_parens(e);
    if (!e || e->kind != NodeKind::CallExpr) return false;
    if (e->children.empty() || !e->children[0]) return false;
    // `f(t)` in a template calls what its arguments find.
    const std::function<bool(const Node&)> names_something = [&](const Node& n) {
        return n.kind == NodeKind::NameRef
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_something(*c); }); };
    if (scope_inside_template(from) && e->children[0]->kind == NodeKind::NameRef && !e->children[0]->is_global_qualified
        && e->children.size() > 1 && e->children[1] && names_something(*e->children[1])) return false;
    const Declaration* fd = sole_function_decl(*e->children[0], from, st);
    if (!fd) return false;
    return is_void_type(declared_return_type(*fd->ast_node));
}

// #2340 — `sizeof(X)` / `alignof(X)` of an ordinary class that is only
// DEFINED further down: `struct X; struct Y { char b[sizeof(X)]; }; struct X
// { int a; };`. The class is incomplete there ([basic.types.general]/5), so
// the expression is ill-formed ([expr.sizeof]/1); every later pass sees the
// one completed class. Judged by document order (`tu_order`), in one
// translation unit, outside templates. A member class is not judged: inside
// a member function of its class it is complete whatever the order
// ([class.mem.general]/7).
void check_sizeof_operand(const Node& n, Scope* from, SymbolTable& st,
                          Diagnostics& diag) {
    const Node* t = n.children.size() == 1 ? n.children[0].get() : nullptr;
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || t->kind != NodeKind::NameRef || t->text.empty() || t->tu_order == 0
        || t->is_global_qualified || scope_inside_template(from)) {
        return;
    }
    LookupRequest req;
    req.path.push_back(t->text);
    req.from_scope = from;
    req.kind = LookupKind::Ordinary;
    const LookupResult res = lookup_visible_at(st, req, t->tu_order);
    if (res.is_ambiguous || res.candidates.size() != 1) return;
    const Declaration* d = res.candidates[0];
    if (!d || d->kind != DeclKind::Type || d->is_template || d->is_specialization
        || !d->ast_node || d->ast_node->kind != NodeKind::ClassDecl
        || !d->owning_scope || d->owning_scope->kind == ScopeKind::Class) {
        return;
    }
    const Node& cls = *d->ast_node;
    bool defined = false;
    for (const auto& c : cls.children) {
        if (c && c->kind == NodeKind::ClassBody) defined = true;
    }
    if (!defined || cls.tu_order == 0 || cls.tu_order < t->tu_order
        || cls.tu_index != t->tu_index
        // The name was already declared here: `struct X;` above the use. A
        // later `struct X { … };` alone leaves an OUTER `X` in force.
        || d->first_decl_order == 0 || d->first_decl_order >= t->tu_order) {
        return;
    }
    diag.error(loc_of(*t), "invalid application of 'sizeof' or 'alignof' to "
                           "incomplete type '" + std::string(t->text)
                               + "': the class is defined later");
}

// `returns` is what the declaration of the enclosing function says. Reset on every nested
// function definition so a helper inside a class body inside a void
// function is judged by its own signature.
enum class Returns { Unknown, Nothing, AValue };

// A name may stand for `void`, and `auto` for anything.
Returns what_returns(const Node* t) {
    if (is_void_type(t)) return Returns::Nothing;
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) t = t->children[0].get();
    if (!t) return Returns::Unknown;
    const Node* named = t;   // `auto& f() { return; }` is refused where the type is deduced
    while ((named->kind == NodeKind::PointerType || named->kind == NodeKind::ReferenceType || named->kind == NodeKind::QualifiedType)
           && !named->children.empty() && named->children[0]) named = named->children[0].get();
    if (named->kind == NodeKind::ConstrainedAutoType || (named->kind == NodeKind::BuiltinType && named->keyword_id == KeywordId::Auto))
        return Returns::Unknown;
    const bool a_value = t->kind == NodeKind::PointerType || t->kind == NodeKind::ReferenceType
        || (t->kind == NodeKind::BuiltinType && t->keyword_id != KeywordId::Void && t->keyword_id != KeywordId::Auto
            && t->text.find("auto") == std::string_view::npos && t->text.find("void") == std::string_view::npos);
    return a_value ? Returns::AValue : Returns::Unknown;
}

void walk(Node& n, Scope* current, Returns returns, SymbolTable& st,
          Diagnostics& diag) {
    Returns child_returns = returns;
    switch (n.kind) {
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
            child_returns = what_returns(declared_return_type(n));
            break;
        // Every other body-introducing shape gets its own (non-void or
        // deduced) return type, so the enclosing function's `void` must
        // not leak into it. `LambdaExpr` matters in practice:
        // `lower_lambdas` copies the body into a synthesised
        // `operator()` but LEAVES the original LambdaExpr in place, so a
        // `[]{ return 1; }` inside a void member function would
        // otherwise be flagged.
        case NodeKind::LambdaExpr:
        case NodeKind::CtorDef:
        case NodeKind::CtorDecl:
        case NodeKind::DtorDef:
        case NodeKind::DtorDecl:
        case NodeKind::OutOfLineDtorDef:
        case NodeKind::RequiresExpr:
            child_returns = Returns::Unknown;
            break;
        default:
            break;
    }

    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;

    if (n.kind == NodeKind::FunctionType && n.children.size() >= 2
        && n.children[1] && n.children[1]->kind == NodeKind::ParamList) {
        const Node& params = *n.children[1];
        for (const auto& p : params.children) {
            if (!p || p->kind != NodeKind::ParamDecl || p->children.empty()) continue;
            const Node* t = p->children[0].get();
            bool qualified = false;
            while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
                qualified = true;
                t = t->children[0].get();
            }
            if (is_void_type(t) && (params.children.size() != 1
                || p->children.size() != 1 || qualified || p->is_pack)) {
                diag.error(loc_of(*p),
                    "parameter of type 'void' must be the only unnamed parameter");
            }
        }
    }

    // [stmt.return]/2 — `return expr;` in a void function.
    if (returns == Returns::Nothing && n.kind == NodeKind::ReturnStmt && !n.children.empty()
        && n.children[0]
        && definitely_non_void(n.children[0].get(), current, st)) {
        diag.error(loc_of(n),
                   "returning a value from a function with return type 'void'");
    }

    if (returns == Returns::AValue && n.kind == NodeKind::ReturnStmt && n.children.empty()) {
        diag.error(loc_of(n), "this function returns a value: 'return' needs one");
    }

    // [dcl.init] — `T y = f();` where `f()` is void.
    // VarDecl children are (Type, Name, Init?).
    if (n.kind == NodeKind::VarDecl && n.children.size() >= 3) {
        const Node* type_n = n.children[0].get();
        const Node* init = n.children[2].get();
        if (type_n && !is_void_type(type_n)
            && is_void_call(init, current, st)) {
            diag.error(loc_of(*init),
                       "cannot initialize a variable of type '"
                           + spell_type(type_n)
                           + "' with an expression of type 'void'");
        }
    }

    if (n.kind == NodeKind::SizeofExpr || n.kind == NodeKind::SizeofType) check_sizeof_operand(n, current, st, diag);

    for (auto& c : n.children) {
        if (c) walk(*c, child_scope, child_returns, st, diag);
    }
}

}  // namespace

void validate_void_usage(SymbolTable& st, Diagnostics& diag, Node& root) {
    walk(root, &st.root(), Returns::Unknown, st, diag);
}
