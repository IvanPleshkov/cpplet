#include "semantics/validate_out_of_line_defs.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/merge_out_of_line_template_members.h"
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

using ast_helpers::child_at;   // #1052 D1 — one definition

// Flatten a qualifier into a lookup path. Every component has to be a
// non-empty `NameRef`: a `TemplateId` (`C<T>::f`), a leading `::` and a
// `decltype` all make the owner something this pass will not judge.
bool name_path(const Node& n, std::vector<std::string_view>& out) {
    if (n.kind == NodeKind::NameRef) {
        if (n.text.empty()) return false;
        out.push_back(n.text);
        return true;
    }
    if (n.kind != NodeKind::QualifiedName || n.children.empty()) return false;
    for (const auto& c : n.children) {
        if (!c || !name_path(*c, out)) return false;
    }
    return true;
}

// Exactly one non-template, non-dependent class *definition* named by
// `path`, as seen from `s`. Ambiguity, a forward declaration, an alias,
// an enum and a class template all yield null.
const Declaration* owner_class(SymbolTable& st,
                               const std::vector<std::string_view>& path,
                               Scope* s) {
    if (path.empty() || !s) return nullptr;
    LookupRequest req;
    req.path = path;
    req.from_scope = s;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
    const Declaration* cls = res.candidates[0];
    if (!cls || cls->kind != DeclKind::Type) return nullptr;
    if (cls->is_dependent || cls->is_template || cls->is_specialization) {
        return nullptr;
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

const Node* class_body_of(const Node& class_decl) {
    for (const auto& c : class_decl.children) {
        if (c && c->kind == NodeKind::ClassBody) return c.get();
    }
    return nullptr;
}

// Does the class body declare a constructor (resp. destructor)? Both
// register in the class scope under the class's own name, so the scope
// map cannot answer this — the body is scanned instead, descending
// through the wrappers a member declaration can sit behind
// (`explicit C();` is a DeclModifierList, `template <class T> C(T);` a
// TemplateDecl).
bool body_declares(const Node& body, bool want_dtor, int depth = 0) {
    if (depth > 3) return false;
    for (const auto& m : body.children) {
        if (!m) continue;
        if (want_dtor) {
            if (m->kind == NodeKind::DtorDecl || m->kind == NodeKind::DtorDef) {
                return true;
            }
        } else if (m->kind == NodeKind::CtorDecl
                   || m->kind == NodeKind::CtorDef) {
            return true;
        }
        if (m->kind == NodeKind::DeclModifierList
            || m->kind == NodeKind::TemplateDecl) {
            if (body_declares(*m, want_dtor, depth + 1)) return true;
        }
    }
    return false;
}

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;
    const Node* head = nullptr;   // the parameters of the template around, null outside of one

    void complain(const Node& at, std::string_view member,
                  const Declaration& cls) const {
        diag.error(loc_of(at),
                   "out-of-line definition of '" + std::string(cls.name)
                       + "::" + std::string(member)
                       + "' does not name a member of '"
                       + std::string(cls.name) + "'");
    }

    // `void C::f() { … }` — declarator is a QualifiedName whose last
    // component names the member. A ctor (`C::C`) is routed to the
    // ClassBody scan; anything that is not a plain NameRef (an
    // `OperatorName`, a conversion-function declarator) is skipped.
    void check_func_def(const Node& fd, Scope* outer) const {
        const Node* name = child_at(fd, 1);
        if (!name || name->kind != NodeKind::QualifiedName
            || name->children.size() < 2) {
            return;
        }
        const Node* member = name->children.back().get();
        if (!member || member->kind != NodeKind::NameRef
            || member->text.empty()) {
            return;
        }
        if (head) return check_template_member(fd, *name, *member, outer);
        std::vector<std::string_view> path;
        for (std::size_t i = 0; i + 1 < name->children.size(); ++i) {
            const Node* c = name->children[i].get();
            if (!c || !name_path(*c, path)) return;
        }
        const Declaration* cls = owner_class(st, path, outer);
        if (!cls) return;
        // A constructor spelled as a FuncDef (`C::C()` with a written
        // return type is ill-formed, but the parser can hand the shape
        // over) — judge it the way CtorDef is judged.
        if (member->text == cls->name) {
            const Node* body = class_body_of(*cls->ast_node);
            if (body && !body_declares(*body, /*want_dtor=*/false)) {
                complain(fd, member->text, *cls);
            }
            return;
        }
        const auto* found = cls->introduced_scope->find_direct(member->text);
        if (found && !found->empty()) return;
        complain(fd, member->text, *cls);
    }

    // `template <class T> int C<T>::f(T) { … }` that was not moved into its class
    // (merge_out_of_line_template_members): judged where `C<T>` is the primary
    // template and each member of the name is provably another function (#1936).
    void check_template_member(const Node& def, const Node& name, const Node& member, Scope* outer) const {
        const Node* const owner = name.children[name.children.size() - 2].get();
        if (!owner || owner->kind != NodeKind::TemplateId || owner->children.size() != 2 || !owner->children[0]
            || !owner->children[1] || !is_own_parameter_list(*owner->children[1])) return;
        std::vector<std::string_view> path;
        for (std::size_t i = 0; i + 2 < name.children.size(); ++i)
            if (!name.children[i] || !name_path(*name.children[i], path)) return;
        if (!name_path(*owner->children[0], path) || !outer) return;
        LookupRequest req;
        req.path = path;
        req.from_scope = outer;
        req.kind = LookupKind::Ordinary;
        req.tu = def.tu_index;
        const LookupResult found = lookup(st, req);
        if (found.is_ambiguous || found.candidates.size() != 1) return;
        const Declaration* const cls = found.candidates[0];
        if (!cls || cls->kind != DeclKind::Type || !cls->is_template || !cls->ast_node
            || cls->ast_node->kind != NodeKind::ClassDecl) return;
        const Node* const body = class_body_of(*cls->ast_node);
        const bool constructor = member.text == cls->name;
        std::size_t seen = 0;
        if (body && members_differ(*body, member.text, constructor, def, seen) && seen
            && !diag.has_error_at(loc_of(def)))   // validate_redeclarations told it
            diag.error(loc_of(def), "out-of-line definition of '" + std::string(cls->name) + "<...>::"
                + std::string(member.text) + "' does not match any declaration in '" + std::string(cls->name) + "'");
    }

    // `<T, N, U...>`: the parameters of the template head around the definition.
    bool is_own_parameter_list(const Node& args) const {
        for (const NodePtr& a : args.children) {
            const Node* arg = a.get();
            if (arg && arg->kind == NodeKind::PackExpansion) arg = child_at(*arg, 0);
            if (!arg || arg->kind != NodeKind::NameRef) return false;
            bool own = false;
            for (const NodePtr& p : head->children) {
                const Node* const name = !p ? nullptr : p->kind == NodeKind::TemplateTypeParam ? child_at(*p, 0)
                    : p->kind == NodeKind::TemplateNonTypeParam ? child_at(*p, 1) : nullptr;
                own = own || (name && name->kind == NodeKind::NameRef && name->text == arg->text);
            }
            if (!own) return false;
        }
        return !args.children.empty();
    }

    // Is each member called `name` a function other than `def`? One that is no function, or
    // that a using-declaration may bring, is not judged.
    static bool members_differ(const Node& in, std::string_view name, bool constructor, const Node& def,
                               std::size_t& seen, int depth = 0) {
        if (depth > 3) return false;
        for (const NodePtr& m : in.children) {
            if (!m) continue;
            const bool ctor = m->kind == NodeKind::CtorDecl || m->kind == NodeKind::CtorDef;
            if (m->kind == NodeKind::DeclModifierList || m->kind == NodeKind::TemplateDecl) {
                if (!members_differ(*m, name, constructor, def, seen, depth + 1)) return false;
            } else if (ctor || m->kind == NodeKind::FuncDecl || m->kind == NodeKind::FuncDef) {
                const Node* const declared = child_at(*m, ctor ? 0 : 1);
                if (ctor != constructor || (!ctor && (!declared || declared->kind != NodeKind::NameRef
                                                      || declared->text != name))) continue;
                if (!semantics::declares_another_function(*m, def)) return false;
                ++seen;
            } else if (m->kind == NodeKind::VarDecl || m->kind == NodeKind::UsingDecl) {
                const Node* const declared = child_at(*m, m->kind == NodeKind::VarDecl ? 1 : 0);
                const Node* const leaf = declared && declared->kind == NodeKind::QualifiedName
                    && !declared->children.empty() ? declared->children.back().get() : declared;
                if (!leaf || leaf->text == name) return false;
            }
        }
        return true;
    }

    // `long S::v = 5;` where the class declares `static int v;` ([dcl.link]/9, [basic.link]/11).
    void check_static_member_def(const Node& def, Scope* outer) const {
        const Node* const name = child_at(def, 1);
        if (head || !name || name->kind != NodeKind::QualifiedName || name->children.size() < 2
            || !name->children.back() || name->children.back()->kind != NodeKind::NameRef) return;
        std::vector<std::string_view> path;
        for (std::size_t i = 0; i + 1 < name->children.size(); ++i)
            if (!name->children[i] || !name_path(*name->children[i], path)) return;
        const Declaration* const cls = owner_class(st, path, outer);
        const Node* const body = cls ? class_body_of(*cls->ast_node) : nullptr;
        for (std::size_t i = 0; body && i < body->children.size(); ++i) {
            const Node* m = body->children[i].get();
            if (m && m->kind == NodeKind::DeclModifierList && !m->children.empty()) m = m->children.back().get();
            const Node* const declared = m && m->kind == NodeKind::VarDecl ? child_at(*m, 1) : nullptr;
            if (declared && declared->kind == NodeKind::NameRef && declared->text == name->children.back()->text
                && semantics::built_in_types_differ(child_at(*m, 0), child_at(def, 0)))
                diag.error(loc_of(def), "'" + std::string(cls->name) + "::" + std::string(declared->text)
                    + "' is defined with another type than the class declares it with");
        }
    }

    // `C::C() { … }` — declarator is QualifiedName(owner…, C).
    void check_ctor_def(const Node& cd, Scope* outer) const {
        const Node* name = child_at(cd, 0);
        if (!name || name->kind != NodeKind::QualifiedName
            || name->children.size() < 2) {
            return;
        }
        if (head && name->children.back()) return check_template_member(cd, *name, *name->children.back(), outer);
        std::vector<std::string_view> path;
        for (std::size_t i = 0; i + 1 < name->children.size(); ++i) {
            const Node* c = name->children[i].get();
            if (!c || !name_path(*c, path)) return;
        }
        const Declaration* cls = owner_class(st, path, outer);
        if (!cls) return;
        const Node* body = class_body_of(*cls->ast_node);
        if (!body || body_declares(*body, /*want_dtor=*/false)) return;
        complain(cd, cls->name, *cls);
    }

    // `C::~C() { … }` — children are (owner, dtor-name, body). Unlike a
    // member function the qualifier names the OWNER itself.
    void check_dtor_def(const Node& dd, Scope* outer) const {
        const Node* qual = child_at(dd, 0);
        if (!qual) return;
        std::vector<std::string_view> path;
        if (!name_path(*qual, path)) return;
        const Declaration* cls = owner_class(st, path, outer);
        if (!cls) return;
        const Node* body = class_body_of(*cls->ast_node);
        if (!body || body_declares(*body, /*want_dtor=*/true)) return;
        complain(dd, "~" + std::string(cls->name), *cls);
    }

    // `struct R::Ctx { … };` — the out-of-line definition of a nested
    // class ([class.nest]/3). The name slot is a QualifiedName whose
    // last component must already be declared as a member TYPE of the
    // owner; the definition COMPLETES that member, it may not
    // introduce one. `register_struct_decl` refuses to register a
    // qualified head with no prior declaration for exactly that
    // reason, so a miss here means the body was never consumed and the
    // nested type stays incomplete — which used to be silent, and cost
    // 26 Placeholders in src/parser/driver.cpp alone (#844).
    //
    // One-sided like its siblings: an unresolvable qualifier, a
    // TemplateId component, a class template owner and a forward
    // declaration all leave `owner_class` null and this pass mute.
    void check_nested_class_def(const Node& cd, Scope* outer) const {
        const Node* name = child_at(cd, 0);
        if (!name || name->kind != NodeKind::QualifiedName
            || name->children.size() < 2) {
            return;
        }
        // Only a DEFINITION is judged. The parser never folds
        // `struct R::Ctx;` into a ClassDecl (it is not a declaration),
        // but check the body anyway so the pass stays honest about the
        // shape it claims to cover.
        bool has_body = false;
        for (const auto& c : cd.children) {
            if (c && c->kind == NodeKind::ClassBody) { has_body = true; break; }
        }
        if (!has_body) return;
        const Node* member = name->children.back().get();
        if (!member || member->kind != NodeKind::NameRef
            || member->text.empty()) {
            return;
        }
        std::vector<std::string_view> path;
        for (std::size_t i = 0; i + 1 < name->children.size(); ++i) {
            const Node* c = name->children[i].get();
            if (!c || !name_path(*c, path)) return;
        }
        const Declaration* cls = owner_class(st, path, outer);
        if (!cls) return;
        const auto* found = cls->introduced_scope->find_direct(member->text);
        if (found) {
            for (const Declaration* d : *found) {
                if (d && d->kind == DeclKind::Type) return;
            }
        }
        complain(cd, member->text, *cls);
    }

    void walk(Node& n, Scope* outer) {
        const Node* const around = head;
        switch (n.kind) {
            case NodeKind::TemplateDecl:
                head = child_at(n, 0);
                break;
            case NodeKind::FuncDef:
                check_func_def(n, outer);
                break;
            case NodeKind::ClassDecl:
                check_nested_class_def(n, outer);
                break;
            case NodeKind::CtorDef:
                check_ctor_def(n, outer);
                break;
            case NodeKind::VarDecl:
                check_static_member_def(n, outer);
                break;
            case NodeKind::OutOfLineDtorDef:
                check_dtor_def(n, outer);
                break;
            default:
                break;
        }
        Scope* s = st.scope_for(&n);
        if (!s) s = outer;
        for (auto& c : n.children) {
            if (c) walk(*c, s);
        }
        head = around;
    }
};

}  // namespace

void validate_out_of_line_defs(SymbolTable& st, Diagnostics& diag, Node& root) {
    Checker ck{st, diag};
    ck.walk(root, &st.root());
}
