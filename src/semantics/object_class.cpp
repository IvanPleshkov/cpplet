#include "semantics/object_class.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace {

const Node* child_at(const Node& n, std::size_t i) {
    return i < n.children.size() ? n.children[i].get() : nullptr;
}

const Node* peel_cv(const Node* type) {
    while (type && type->kind == NodeKind::QualifiedType) {
        type = child_at(*type, 0);
    }
    return type;
}

// The identifier naming the class behind a declared type slot, for the
// access form in hand: `.` wants the class itself (possibly behind a
// reference), `->` wants exactly one pointer level. Everything else —
// arrays, template-ids, member pointers, `auto`, two pointer levels —
// returns null.
const Node* class_name_of_type(const Node* type, bool arrow) {
    type = peel_cv(type);
    if (type && type->kind == NodeKind::ReferenceType) {
        type = peel_cv(child_at(*type, 0));
    }
    if (arrow) {
        if (!type || type->kind != NodeKind::PointerType) return nullptr;
        type = peel_cv(child_at(*type, 0));
    }
    if (!type || type->kind != NodeKind::NameRef) return nullptr;
    return type;
}

// Exactly one declaration for `name` as seen from `s`, or null.
// Ambiguity and overload sets both mean "not pinned down".
const Declaration* sole(SymbolTable& st, std::string_view name, Scope* s) {
    if (name.empty()) return nullptr;
    LookupRequest req;
    req.path.push_back(name);
    req.from_scope = s;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
    return res.candidates[0];
}

}  // namespace

const Declaration* object_class(SymbolTable& st, const Node& obj,
                                Scope* from, bool arrow) {
    if (obj.kind != NodeKind::NameRef) return nullptr;
    // `lookup` hands back pointers into a thread_local buffer that the
    // next call invalidates, so the type's spelling is copied out of the
    // first result before the second lookup runs.
    std::string type_name;
    Scope* type_scope = from;
    {
        const Declaration* var = sole(st, obj.text, from);
        if (!var || var->kind != DeclKind::Variable) return nullptr;
        if (var->is_dependent) return nullptr;
        const Node* decl = var->ast_node;
        if (!decl) return nullptr;
        if (decl->kind != NodeKind::VarDecl
            && decl->kind != NodeKind::ParamDecl) {
            return nullptr;
        }
        const Node* type = class_name_of_type(child_at(*decl, 0), arrow);
        if (!type) return nullptr;
        type_name = std::string(type->text);
        // The type name is spelled where the object was declared, not
        // where it is used — a different `C` may be visible here.
        if (var->owning_scope) type_scope = var->owning_scope;
    }
    const Declaration* cls = sole(st, type_name, type_scope);
    if (!cls || cls->kind != DeclKind::Type) return nullptr;
    if (cls->is_template || cls->is_dependent) return nullptr;
    if (!cls->introduced_scope
        || cls->introduced_scope->kind != ScopeKind::Class) {
        return nullptr;
    }
    if (!cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    return cls;
}
