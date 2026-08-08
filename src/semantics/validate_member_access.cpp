#include "semantics/validate_member_access.h"

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

const Node* child_at(const Node& n, std::size_t i) {
    return i < n.children.size() ? n.children[i].get() : nullptr;
}

// A class whose access levels can be trusted at face value: it must be a
// definition, introduce no bases (an inherited member of the same name
// could be public), and declare no `friend` of any shape (a friend may
// legally reach the member from a context this pass classifies as
// "outside").
bool plain_class_definition(const Node& cls) {
    const Node* body = nullptr;
    for (const auto& c : cls.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList) {
            return false;
        }
        if (c->kind == NodeKind::ClassBody) body = c.get();
    }
    if (!body) return false;
    for (const auto& m : body->children) {
        if (!m || m->kind != NodeKind::DeclModifierList) continue;
        for (const auto& mod : m->children) {
            if (mod && mod->kind == NodeKind::TokenKw
                && mod->keyword_id == KeywordId::Friend) {
                return false;
            }
        }
    }
    return true;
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

// An out-of-line member definition (`void C::f() {…}`, `C::C() {…}`) is
// inside the class for access purposes even though it sits at namespace
// scope. Its declarator name is a QualifiedName; anything with one in a
// non-body slot is left alone.
bool defines_a_member_out_of_line(const Node& fn) {
    for (const auto& c : fn.children) {
        if (!c) continue;
        if (c->kind == NodeKind::Block || c->kind == NodeKind::TryStmt) continue;
        if (c->kind == NodeKind::QualifiedName) return true;
    }
    return false;
}

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;

    // Exactly one declaration for `name` as seen from `s`, or null.
    // Ambiguity and overload sets both mean "not pinned down".
    const Declaration* sole(std::string_view name, Scope* s) const {
        if (name.empty()) return nullptr;
        LookupRequest req;
        req.path.push_back(name);
        req.from_scope = s;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
        return res.candidates[0];
    }

    // The class the object of a member access belongs to, when the object
    // is a bare identifier naming a variable or parameter whose declared
    // type is a bare class-type identifier (behind at most a
    // cv-qualifier, one reference, and — for `->` — one pointer level).
    // Every other shape returns null.
    const Declaration* object_class(const Node& obj, Scope* s,
                                    bool arrow) const {
        if (obj.kind != NodeKind::NameRef) return nullptr;
        // `lookup` hands back pointers into a thread_local buffer that
        // the next call invalidates, so the type's spelling is copied
        // out of the first result before the second lookup runs.
        std::string_view type_name;
        Scope* type_scope = s;
        {
            const Declaration* var = sole(obj.text, s);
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
            type_name = type->text;
            // The type name is spelled where the object was declared, not
            // where it is used — a different `C` may be visible here.
            if (var->owning_scope) type_scope = var->owning_scope;
        }
        const Declaration* cls = sole(type_name, type_scope);
        if (!cls || cls->kind != DeclKind::Type) return nullptr;
        if (cls->is_template || cls->is_dependent) return nullptr;
        if (!cls->introduced_scope
            || cls->introduced_scope->kind != ScopeKind::Class) {
            return nullptr;
        }
        if (!cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl) {
            return nullptr;
        }
        if (!plain_class_definition(*cls->ast_node)) return nullptr;
        return cls;
    }

    void check(const Node& access, Scope* s) const {
        const bool arrow = access.punct_id == PunctuatorId::Arrow;
        if (!arrow && access.punct_id != PunctuatorId::Dot) return;
        const Node* obj = child_at(access, 0);
        const Node* member = child_at(access, 1);
        if (!obj || !member) return;
        if (member->kind != NodeKind::NameRef || member->text.empty()) return;

        const Declaration* cls = object_class(*obj, s, arrow);
        if (!cls) return;
        const auto* found = cls->introduced_scope->find_direct(member->text);
        if (!found || found->empty()) return;

        // A single public (or unclassified) declaration of the name makes
        // the access potentially valid — say nothing.
        Declaration::Access level = Declaration::Access::Unspecified;
        for (const Declaration* d : *found) {
            if (!d) return;
            if (d->access != Declaration::Access::Private
                && d->access != Declaration::Access::Protected) {
                return;
            }
            level = d->access;
        }
        const char* what = level == Declaration::Access::Private
                               ? "private" : "protected";
        diag.error(loc_of(*member),
                   "'" + std::string(member->text) + "' is a "
                       + std::string(what) + " member of '"
                       + std::string(cls->name) + "'");
    }

    void walk(Node& n, Scope* outer) const {
        Scope* s = st.scope_for(&n);
        if (!s) s = outer;
        switch (n.kind) {
            // Any context that could be a member, a nested class, a
            // default member initialiser or a friend body lives under a
            // ClassDecl. None of them is judged.
            case NodeKind::ClassDecl:
                return;
            case NodeKind::FuncDef:
            case NodeKind::CtorDef:
            case NodeKind::DtorDef:
                if (defines_a_member_out_of_line(n)) return;
                break;
            case NodeKind::MemberAccess:
                check(n, s);
                break;
            default:
                break;
        }
        for (auto& c : n.children) {
            if (c) walk(*c, s);
        }
    }
};

}  // namespace

void validate_member_access(SymbolTable& st, Diagnostics& diag, Node& root) {
    Checker ck{st, diag};
    ck.walk(root, &st.root());
}
