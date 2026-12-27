#include "semantics/validate_aggregate_init.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/aggregate.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

// Resolve a type AST (NameRef or QualifiedName) to a class Declaration
// in `from`'s scope chain. Returns nullptr for non-class types,
// unresolvable names, or ambiguous lookups. A `TemplateId` also lands
// here as nullptr and that is CORRECT for this pass: it runs in the PRE
// segment, before `instantiate_all`, so the class instance a
// `Vec<int>{…}` names does not exist yet. Same shape as
// validate_designated_inits.cpp — the two passes walk identically.
const Declaration* resolve_class_type(const Node& type_node, Scope* from,
                                       const SymbolTable& st) {
    std::vector<std::string_view> path;
    if (type_node.kind == NodeKind::NameRef) {
        if (type_node.text.empty()) return nullptr;
        path.push_back(type_node.text);
    } else if (type_node.kind == NodeKind::QualifiedName) {
        for (const auto& c : type_node.children) {
            if (c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = from;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    // `struct S` beside a function `S`: the name is the function's.
    for (const Declaration* d : res.candidates)
        if (d->kind != DeclKind::Type) return nullptr;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type
            && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl) {
            return d;
        }
    }
    return nullptr;
}

// The number of arguments a single constructor accepts, as the closed
// window [min, max]: `max` is its parameter count, `min` drops the
// trailing run of defaulted parameters.
struct ArityWindow {
    std::size_t min = 0;
    std::size_t max = 0;
    bool accepts(std::size_t n) const { return n >= min && n <= max; }
};

const Node* param_list_of(const Node& ctor) {
    for (const auto& c : ctor.children) {
        if (c && c->kind == NodeKind::ParamList) return c.get();
    }
    return nullptr;
}

// Can this parameter type be an `initializer_list`? Such a constructor
// accepts a list of ANY length, so no arity window can rule it out and the
// whole class is skipped. Deliberately loose: a type that mentions the name
// anywhere counts, and so does one whose alias — of the class, of a namespace,
// an alias template — does ([dcl.typedef]/1: an alias names the same type), or
// whose qualifier is a template argument list nobody has instantiated yet.
bool may_be_initializer_list(const Node& n, Scope* scope,
                             const SymbolTable& st, int depth) {
    if (depth > 32) return true;
    std::vector<std::string_view> path;
    if (n.kind == NodeKind::NameRef) {
        if (n.text == "initializer_list") return true;
        if (!n.text.empty()) path.push_back(n.text);
    } else if (n.kind == NodeKind::QualifiedName) {
        for (const auto& c : n.children) {
            if (!c) continue;
            const Node* head = c.get();
            if (head->kind == NodeKind::TemplateId) {
                if (c.get() != n.children.back().get()) return true;
                head = head->children.empty() ? nullptr : head->children[0].get();
            }
            if (!head || head->kind != NodeKind::NameRef) continue;
            if (head->text == "initializer_list") return true;
            path.push_back(head->text);
        }
    }
    if (!path.empty() && scope) {
        LookupRequest req;
        req.path = std::move(path);
        req.from_scope = scope;
        req.kind = LookupKind::Ordinary;
        const LookupResult res = lookup(st, req);
        for (const Declaration* d : res.candidates) {
            const Node* target = d->kind == DeclKind::Type && d->ast_node
                ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
            if (target && may_be_initializer_list(*target, d->owning_scope, st, depth + 1))
                return true;
        }
    }
    for (const auto& c : n.children) {
        if (!c) continue;
        // The components of a qualified name were looked up together.
        if (n.kind == NodeKind::QualifiedName && c->kind == NodeKind::NameRef) continue;
        if (may_be_initializer_list(*c, scope, st, depth)) return true;
    }
    return false;
}

// Collect one arity window per constructor of `body`. Returns false
// when ANY shape in the class body makes the answer uncertain — the
// caller must then emit nothing at all for that class:
//   - a template constructor (arity/type deduction);
//   - a `UsingDirective`, which is how `using Base::Base;` inherited
//     constructors are spelled — the base's ctors are not in this body;
//   - a parameter list holding anything but ParamDecls (C-varargs, and
//     any shape this pass does not model);
//   - a pack parameter (`Args... args`) — any arity;
//   - an `initializer_list` parameter — any list length.
bool collect_ctor_windows(const Node& body, Scope* scope, const SymbolTable& st,
                          std::vector<ArityWindow>& out) {
    for (const auto& c : body.children) {
        if (!c) continue;
        if (c->kind == NodeKind::UsingDecl
            || c->kind == NodeKind::UsingDirective) return false;
        if (c->kind == NodeKind::TemplateDecl) {
            if (semantics::template_wraps_ctor(*c)) return false;
            continue;
        }
        const Node* probe = semantics::peel_member(c.get());
        if (!probe || !semantics::is_ctor_node(*probe)) continue;
        const Node* pl = param_list_of(*probe);
        if (!pl) return false;  // unspelled parameter list — unknown shape
        std::size_t trailing_defaults = 0;
        bool run_alive = true;
        for (std::size_t i = pl->children.size(); i-- > 0;) {
            const Node* p = pl->children[i].get();
            if (!p || p->kind != NodeKind::ParamDecl) return false;
            if (p->is_pack) return false;
            if (!p->children.empty() && p->children[0]
                && may_be_initializer_list(*p->children[0], scope, st, 0)) return false;
            // Same default-argument test as overload_candidates.cpp's
            // `carry_default_args_forward` (#891): the parser always
            // gives a defaulted parameter the three-child shape
            // (Type, NameRef, Init), synthesizing an empty NameRef for
            // an unnamed one.
            const bool defaulted = p->children.size() >= 3 && p->children[2];
            if (run_alive && defaulted) {
                ++trailing_defaults;
            } else {
                run_alive = false;
            }
        }
        ArityWindow w;
        w.max = pl->children.size();
        w.min = w.max - trailing_defaults;
        out.push_back(w);
    }
    return true;
}

// A literal: its type is never the class, so it is no copy or move.
bool is_literal(const Node& n) {
    switch (n.kind) {
        case NodeKind::IntegerLit: case NodeKind::FloatLit: case NodeKind::CharLit:
        case NodeKind::BoolLit: case NodeKind::StringLit: case NodeKind::NullPtrLit:
            return true;
        default:
            return false;
    }
}

// `args`: the elements of `T x{…}` / `T{…}` (an InitList) or the arguments
// of `T x(…)` / `T(…)` (an ArgList).
void check_construction(const Node& type_n, const Node& args, Scope* scope,
                        const SymbolTable& st, Diagnostics& diag) {
    std::size_t elems = 0;
    bool literals = true;
    for (const auto& c : args.children) {
        if (!c) continue;
        // A designated list is validate_designated_inits' business, and
        // a pack expansion has an element count nobody knows here.
        if (c->kind == NodeKind::DesignatedInit) return;
        if (c->kind == NodeKind::PackExpansion) return;
        literals = literals && is_literal(*c);
        ++elems;
    }
    // 0 elements is value-initialisation and 1 element can be a copy,
    // move or converting construction — deciding either needs the
    // element's type, which this pass does not compute.
    if (elems == 0 || (elems == 1 && !literals)) return;

    if (type_n.kind == NodeKind::ArrayType && !type_n.children.empty() && type_n.children[0]) {
        for (const auto& c : args.children) {
            if (c && c->kind == NodeKind::InitList)
                check_construction(*type_n.children[0], *c, scope, st, diag);
        }
        return;
    }
    const Declaration* class_decl = resolve_class_type(type_n, scope, st);
    if (!class_decl) return;
    const bool braces = args.kind == NodeKind::InitList;
    const semantics::AggregateVerdict verdict = semantics::classify_aggregate(class_decl);
    const Node* body = semantics::class_body_of(class_decl);
    if (!body) return;
    switch (verdict) {
        case semantics::AggregateVerdict::NotAClass:
        case semantics::AggregateVerdict::Aggregate:
            return;
        case semantics::AggregateVerdict::DeclaredCtor:
            // The overload resolution of a parenthesised call reports it.
            if (!braces || elems < 2) return;
            break;
        case semantics::AggregateVerdict::NonPublicData:
        case semantics::AggregateVerdict::BadBase:
        case semantics::AggregateVerdict::VirtualFn:
        case semantics::AggregateVerdict::InheritedVirtualFn:
            // The implicit constructors take no argument or an object of
            // the class. A specialisation may declare others.
            if (class_decl->is_template || class_decl->template_decl_node) return;
            break;
    }
    std::vector<ArityWindow> windows;
    Scope* class_scope = class_decl->introduced_scope
        ? class_decl->introduced_scope : class_decl->owning_scope;
    if (!collect_ctor_windows(*body, class_scope, st, windows)) return;
    if (windows.empty() && verdict == semantics::AggregateVerdict::DeclaredCtor) return;
    for (const ArityWindow& w : windows) {
        if (w.accepts(elems)) return;
    }
    const std::string name(class_decl->name);
    diag.error(loc_of(args),
        std::string(braces ? "brace-initializer with " : "initializer with ")
        + std::to_string(elems) + (elems == 1 ? " element" : " elements")
        + " matches no constructor of non-aggregate '" + name + "'");
}

const Node* call_arguments(const Node& init) {
    if (init.kind == NodeKind::InitList || init.kind == NodeKind::ArgList) return &init;
    if (init.kind == NodeKind::ParenGroup && init.children.size() == 1 && init.children[0]
        && init.children[0]->kind == NodeKind::ArgList) return init.children[0].get();
    return nullptr;
}

enum class Templated { No, Signature, Body };

// `returned`: the declared return type of the enclosing function, null in a
// lambda.
void walk(Node& n, Scope* current, SymbolTable& st, Diagnostics& diag,
          const Node* returned, Templated templated = Templated::No) {
    // An ill-formed requirement of a template is not satisfied ([expr.prim.req.general]/5), and an ill-formed operand
    // in its signature is a deduction failure ([temp.deduct.general]/8).
    if (templated != Templated::No && n.kind == NodeKind::RequiresExpr) return;
    if (templated == Templated::Signature
        && (n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::SizeofExpr || n.kind == NodeKind::NoexceptExpr)) return;
    if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::ConceptDecl) templated = Templated::Signature;
    else if (n.kind == NodeKind::Block && templated != Templated::No) templated = Templated::Body;
    const Node* type = nullptr;
    const Node* args = nullptr;
    if (n.kind == NodeKind::VarDecl && n.children.size() >= 3
        && n.children[0] && n.children[2]) {
        type = n.children[0].get();
        args = call_arguments(*n.children[2]);
    } else if (n.kind == NodeKind::CallExpr && n.children.size() == 2
               && n.children[0] && n.children[1]) {
        type = n.children[0].get();
        args = call_arguments(*n.children[1]);
    } else if (n.kind == NodeKind::ReturnStmt && n.children.size() == 1 && n.children[0]
               && n.children[0]->kind == NodeKind::InitList) {
        type = returned;
        args = n.children[0].get();
    }
    if (type && args) check_construction(*type, *args, current, st, diag);
    if (n.kind == NodeKind::FuncDef && !n.children.empty()) returned = n.children[0].get();
    if (n.kind == NodeKind::LambdaExpr) returned = nullptr;
    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    for (auto& c : n.children) {
        if (c) walk(*c, child_scope, st, diag, returned, templated);
    }
}

}  // namespace

void validate_aggregate_init(SymbolTable& st, Diagnostics& diag, Node& root) {
    walk(root, &st.root(), st, diag, nullptr);
}

namespace {
// `returned`: the return type of the function around `n`, null when unknown.
void walk_arrays(Node& n, Scope* scope, SymbolTable& st, Diagnostics& diag, const Node* returned) {
    // Uninstantiated templates and discarded branches are not declarations
    // to diagnose. Instance diagnostics retain their existing on-use owner.
    if (n.kind == NodeKind::TemplateDecl) return;
    if (Scope* own = st.scope_for(&n)) scope = own;
    if (n.kind == NodeKind::VarDecl && n.children.size() >= 3 && n.children[0] && n.children[2]) {
        const char* error = array_initialization_error(*n.children[2], *n.children[0], st, scope);
        if (!error)
            error = explicit_list_constructor_error(*n.children[2], *n.children[0],
                                                    /*returned=*/false, st, scope);
        if (error) diag.error(loc_of(*n.children[2]), error);
    } else if (n.kind == NodeKind::ReturnStmt && n.children.size() == 1 && n.children[0] && returned) {
        if (const char* error = explicit_list_constructor_error(*n.children[0], *returned, true, st, scope))
            diag.error(loc_of(*n.children[0]), error);
    }
    if (n.kind == NodeKind::FuncDef && !n.children.empty()) returned = n.children[0].get();
    if (n.kind == NodeKind::LambdaExpr) returned = nullptr;
    for (auto& c : n.children) if (c) walk_arrays(*c, scope, st, diag, returned);
}
}

void validate_array_initializers(SymbolTable& st, Diagnostics& diag, Node& root) {
    walk_arrays(root, &st.root(), st, diag, nullptr);
}
