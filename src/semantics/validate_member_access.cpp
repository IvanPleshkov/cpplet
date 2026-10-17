#include "semantics/validate_member_access.h"

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/object_class.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

using ast_helpers::child_at;   // #1052 D1 — one definition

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

    // The class the object of a member access belongs to (see
    // `object_class`), narrowed further to a class whose access levels can
    // be trusted at face value.
    const Declaration* access_checkable_class(const Node& obj, Scope* s,
                                              bool arrow) const {
        const Declaration* cls = ::object_class(st, obj, s, arrow);
        if (!cls) return nullptr;
        if (!plain_class_definition(*cls->ast_node)) return nullptr;
        return cls;
    }

    // H6 (#1848, #2158) — [class.member.lookup]/6 for a member ACCESS
    // `obj.f` / `p->f`: the receiver class declares nothing of that name
    // and its bases' lookup set is INVALID (two different declaration
    // sets that neither dominates — `D : B1, B2` with `B1::f()` and
    // `B2::f(int)`, or `D : B<char>, B<long>`), so the program is
    // ill-formed before overload resolution. The verdict is the ONE
    // member-lookup model's (lookup.cpp `collect_from_bases`); before,
    // the member-call path merged both bases' `f` and let arity pick.
    // One-sided: a receiver class that is a template pattern (or a
    // body inside one) is not judged — a dependent base may still
    // supply or hide the name per instance.
    bool report_ambiguous_member(const Node& obj, const Node& member,
                                 Scope* s, bool arrow) const {
        if (s && scope_inside_template(s)) return false;
        const Declaration* cls = ::object_class(st, obj, s, arrow);
        if (!cls || cls->is_template || cls->bases.empty()) return false;
        if (!cls->introduced_scope
            || scope_inside_template(cls->introduced_scope)) {
            return false;
        }
        if (cls->name == member.text) return false;
        if (const auto* own = cls->introduced_scope->find_direct(member.text)) {
            if (!own->empty()) return false;
        }
        std::vector<Declaration*> found;
        bool ambiguous = false;
        bool undecided = false;   // H6 r2 — an unknown base: not proven
        collect_class_base_members(cls, member.text, found, ambiguous,
                                   &undecided);
        if (!ambiguous || undecided || found.size() < 2) return false;
        diag.error(loc_of(member), "member '" + std::string(member.text)
                                       + "' found in multiple base classes"
                                         " of different types");
        return true;
    }

    void check(const Node& access, Scope* s) const {
        const bool arrow = access.punct_id == PunctuatorId::Arrow;
        if (!arrow && access.punct_id != PunctuatorId::Dot) return;
        const Node* obj = child_at(access, 0);
        const Node* member = child_at(access, 1);
        if (!obj || !member) return;
        if (member->kind != NodeKind::NameRef || member->text.empty()) return;

        if (report_ambiguous_member(*obj, *member, s, arrow)) return;
        const Declaration* cls = access_checkable_class(*obj, s, arrow);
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
