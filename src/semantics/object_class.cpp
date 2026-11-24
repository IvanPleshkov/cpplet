#include "semantics/object_class.h"

#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace {

using ast_helpers::child_at;   // #1052 D1 — one definition

using ast_helpers::peel_cv;   // #1052 D2 — one definition

// The name node behind a declared type slot, for the access form in hand:
// `.` wants the class itself (possibly behind a reference), `->` wants
// exactly one pointer level. Everything else — arrays, member pointers,
// `auto`, two pointer levels — returns null. `allow_template_id` also
// accepts `Tmpl<Args>` and hands back the node naming the TEMPLATE (#530).
const Node* class_name_of_type(const Node* type, bool arrow,
                               bool allow_template_id) {
    type = peel_cv(type);
    if (type && type->kind == NodeKind::ReferenceType) {
        type = peel_cv(child_at(*type, 0));
    }
    if (arrow) {
        if (!type || type->kind != NodeKind::PointerType) return nullptr;
        type = peel_cv(child_at(*type, 0));
    }
    if (allow_template_id && type && type->kind == NodeKind::TemplateId) {
        type = peel_cv(child_at(*type, 0));
        if (type && type->kind == NodeKind::QualifiedName) return type;
    }
    if (!type || type->kind != NodeKind::NameRef) return nullptr;
    return type;
}

// Flatten `A::B::C` (or a bare `C`) into a lookup path. Any component
// that is not a non-empty NameRef — a leading `::`, a nested template-id,
// a decltype — makes the whole name unusable.
bool name_path(const Node& n, std::vector<std::string>& out) {
    if (n.kind == NodeKind::NameRef) {
        if (n.text.empty()) return false;
        out.emplace_back(n.text);
        return true;
    }
    if (n.kind != NodeKind::QualifiedName || n.children.empty()) return false;
    for (const auto& c : n.children) {
        if (!c || !name_path(*c, out)) return false;
    }
    return true;
}

// Exactly one declaration for `path` as seen from `s`, or null.
// Ambiguity and overload sets both mean "not pinned down".
// `at` — the asking node's `tu_order`: a block-scope declaration made
// after it is not visible there (#2612, lookup.h `lookup_declared_before`).
const Declaration* sole(SymbolTable& st, const std::vector<std::string>& path,
                        Scope* s, std::uint32_t at = 0) {
    if (path.empty()) return nullptr;
    LookupRequest req;
    req.path.reserve(path.size());
    for (const std::string& c : path) req.path.push_back(c);
    req.from_scope = s;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup_declared_before(st, req, at);
    if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
    return res.candidates[0];
}

const Declaration* sole(SymbolTable& st, std::string_view name, Scope* s,
                        std::uint32_t at) {
    if (name.empty()) return nullptr;
    return sole(st, std::vector<std::string>{std::string(name)}, s, at);
}

// The class definition a already-extracted name node stands for. Shared by
// the object-expression tier and by `class_named_by_type`.
const Declaration* class_from_name(SymbolTable& st, const Node& name,
                                   Scope* from, bool allow_template) {
    std::vector<std::string> path;
    if (!name_path(name, path)) return nullptr;
    const Declaration* cls = sole(st, path, from, name.tu_order);
    if (!cls || cls->kind != DeclKind::Type) return nullptr;
    if (cls->is_dependent) return nullptr;
    if (cls->is_template) {
        // The template tier reads argument-independent facts off the
        // PRIMARY definition only.
        if (!allow_template || cls->is_specialization) return nullptr;
        const Scope* body = class_scope_of(*cls);
        if (!body || !body->ast_node
            || body->ast_node->kind != NodeKind::ClassDecl) {
            return nullptr;
        }
        return cls;
    }
    if (!cls->introduced_scope
        || cls->introduced_scope->kind != ScopeKind::Class) {
        return nullptr;
    }
    if (!cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    return cls;
}

const Declaration* resolve(SymbolTable& st, const Node& obj, Scope* from,
                           bool arrow, bool allow_template) {
    if (obj.kind != NodeKind::NameRef) return nullptr;
    // `lookup` hands back pointers into a thread_local buffer that the
    // next call invalidates, so the type's spelling is copied out of the
    // first result before the second lookup runs.
    std::vector<std::string> type_path;
    Scope* type_scope = from;
    std::uint32_t type_at = 0;
    {
        const Declaration* var = sole(st, obj.text, from, obj.tu_order);
        if (!var || var->kind != DeclKind::Variable) return nullptr;
        if (var->is_dependent) return nullptr;
        const Node* decl = var->ast_node;
        if (!decl) return nullptr;
        if (decl->kind != NodeKind::VarDecl
            && decl->kind != NodeKind::ParamDecl) {
            return nullptr;
        }
        const Node* type =
            class_name_of_type(child_at(*decl, 0), arrow, allow_template);
        if (!type) return nullptr;
        if (!name_path(*type, type_path)) return nullptr;
        type_at = type->tu_order;
        // The type name is spelled where the object was declared, not
        // where it is used — a different `C` may be visible here.
        if (var->owning_scope) type_scope = var->owning_scope;
    }
    const Declaration* cls = sole(st, type_path, type_scope, type_at);
    if (!cls || cls->kind != DeclKind::Type) return nullptr;
    if (cls->is_dependent) return nullptr;
    if (cls->is_template) {
        // The template tier reads argument-independent facts off the
        // PRIMARY definition only.
        if (!allow_template || cls->is_specialization) return nullptr;
        const Scope* body = class_scope_of(*cls);
        if (!body || !body->ast_node
            || body->ast_node->kind != NodeKind::ClassDecl) {
            return nullptr;
        }
        return cls;
    }
    if (!cls->introduced_scope
        || cls->introduced_scope->kind != ScopeKind::Class) {
        return nullptr;
    }
    if (!cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    return cls;
}

}  // namespace

const Declaration* class_named_by_type(SymbolTable& st, const Node& type,
                                       Scope* from) {
    const Node* name = class_name_of_type(&type, /*arrow=*/false,
                                          /*allow_template_id=*/true);
    if (!name) return nullptr;
    return class_from_name(st, *name, from, /*allow_template=*/true);
}

const Scope* class_scope_of(const Declaration& cls) {
    const Scope* s = cls.introduced_scope;
    if (!s) return nullptr;
    if (s->kind == ScopeKind::Class) return s;
    if (s->kind != ScopeKind::TemplateParams) return nullptr;
    const Scope* body = nullptr;
    for (const Scope* c : s->children) {
        if (!c || c->kind != ScopeKind::Class) continue;
        if (body) return nullptr;   // more than one — not pinned down
        body = c;
    }
    return body;
}

const Declaration* object_class(SymbolTable& st, const Node& obj,
                                Scope* from, bool arrow) {
    return resolve(st, obj, from, arrow, /*allow_template=*/false);
}

const Declaration* object_class_or_template(SymbolTable& st, const Node& obj,
                                            Scope* from, bool arrow) {
    return resolve(st, obj, from, arrow, /*allow_template=*/true);
}
