#include "semantics/validate_aggregate_init.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/aggregate.h"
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

// Does this parameter's subtree name `initializer_list`? Such a
// constructor accepts a list of ANY length, so no arity window can rule
// it out and the whole class is skipped. Cheap and deliberately loose:
// it matches `std::initializer_list<T>`, a using-alias spelled
// `initializer_list`, and anything else mentioning the name.
bool mentions_initializer_list(const Node& n) {
    if (n.kind == NodeKind::NameRef && n.text == "initializer_list") {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && mentions_initializer_list(*c)) return true;
    }
    return false;
}

// True when this TemplateDecl wraps a constructor — a template ctor can
// deduce any parameter types, and (with a pack) any arity, so the class
// it lives in is not decidable here.
bool wraps_ctor(const Node& template_decl) {
    const Node* inner = template_wrapped_decl(template_decl);
    if (!inner) return false;
    if (inner->kind == NodeKind::TemplateDecl) return wraps_ctor(*inner);
    inner = semantics::peel_member(inner);
    return inner && semantics::is_ctor_node(*inner);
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
bool collect_ctor_windows(const Node& body, std::vector<ArityWindow>& out) {
    for (const auto& c : body.children) {
        if (!c) continue;
        if (c->kind == NodeKind::UsingDecl
            || c->kind == NodeKind::UsingDirective) return false;
        if (c->kind == NodeKind::TemplateDecl) {
            if (wraps_ctor(*c)) return false;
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
            if (mentions_initializer_list(*p)) return false;
            // Same default-argument test as overload.cpp's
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

void check_var_decl(const Node& type_n, const Node& init, Scope* scope,
                    const SymbolTable& st, Diagnostics& diag) {
    std::size_t elems = 0;
    for (const auto& c : init.children) {
        if (!c) continue;
        // A designated list is validate_designated_inits' business, and
        // a pack expansion has an element count nobody knows here.
        if (c->kind == NodeKind::DesignatedInit) return;
        if (c->kind == NodeKind::PackExpansion) return;
        ++elems;
    }
    // 0 elements is value-initialisation and 1 element can be a copy,
    // move or converting construction — deciding either needs the
    // element's type, which this pass does not compute.
    if (elems < 2) return;

    const Declaration* class_decl = resolve_class_type(type_n, scope, st);
    if (!class_decl) return;
    // ONLY the "user-declared constructor" leg. The other non-aggregate
    // legs (private data, virtual function, bad base) reject a
    // positional list for a different reason and are out of scope here.
    if (semantics::classify_aggregate(class_decl)
        != semantics::AggregateVerdict::DeclaredCtor) {
        return;
    }
    const Node* body = semantics::class_body_of(class_decl);
    if (!body) return;

    std::vector<ArityWindow> windows;
    if (!collect_ctor_windows(*body, windows)) return;
    if (windows.empty()) return;  // cannot happen given DeclaredCtor
    for (const ArityWindow& w : windows) {
        if (w.accepts(elems)) return;
    }
    diag.error(loc_of(init),
        "brace-initializer with " + std::to_string(elems)
        + " elements matches no constructor of non-aggregate '"
        + std::string(class_decl->name) + "'");
}

void walk(Node& n, Scope* current, SymbolTable& st, Diagnostics& diag) {
    // VarDecl is the one position whose target type is known without
    // overload resolution: declared type in children[0], initialiser in
    // children[2]. `T{…}` prvalue expressions, new-expressions, NSDMIs
    // and member-init lists need the callee's parameter type and are
    // left to the routing fix.
    if (n.kind == NodeKind::VarDecl && n.children.size() >= 3
        && n.children[0] && n.children[2]) {
        const Node& init = *n.children[2];
        if (init.kind == NodeKind::InitList) {
            check_var_decl(*n.children[0], init, current, st, diag);
        }
    }
    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    for (auto& c : n.children) {
        if (c) walk(*c, child_scope, st, diag);
    }
}

}  // namespace

void validate_aggregate_init(SymbolTable& st, Diagnostics& diag, Node& root) {
    walk(root, &st.root(), st, diag);
}

namespace {
void walk_arrays(Node& n, Scope* scope, SymbolTable& st, Diagnostics& diag) {
    // Uninstantiated templates and discarded branches are not declarations
    // to diagnose. Instance diagnostics retain their existing on-use owner.
    if (n.kind == NodeKind::TemplateDecl) return;
    if (Scope* own = st.scope_for(&n)) scope = own;
    if (n.kind == NodeKind::VarDecl && n.children.size() >= 3 && n.children[0] && n.children[2])
        if (const char* error = array_initialization_error(*n.children[2], *n.children[0], st, scope))
            diag.error(loc_of(*n.children[2]), error);
    for (auto& c : n.children) if (c) walk_arrays(*c, scope, st, diag);
}
}

void validate_array_initializers(SymbolTable& st, Diagnostics& diag, Node& root) {
    walk_arrays(root, &st.root(), st, diag);
}
