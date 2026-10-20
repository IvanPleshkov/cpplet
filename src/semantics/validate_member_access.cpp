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

#include <algorithm>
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

// #2237 — the names of the namespace-scope FUNCTIONS a class befriends
// ([class.friend]), the only contexts outside the class this pass walks
// that may still reach its private members: a friend CLASS's members
// are class bodies or out-of-line member definitions, which `walk`
// skips anyway, and a friend member of another class (`friend int
// Y::m();`) is an out-of-line definition too. Bases do not matter
// either: every check below reads the class's OWN declarations of the
// name, which hide an inherited one. False when the class has no body
// or a friend declaration has a shape this reader cannot name
// (`friend Y;` and `friend int f(int), g();` stay unfolded) — then the
// class is not judged at all.
bool friend_function_names(const Node& cls,
                           std::vector<std::string_view>& out) {
    const Node* body = nullptr;
    for (const auto& c : cls.children) {
        if (c && c->kind == NodeKind::ClassBody) body = c.get();
    }
    if (!body) return false;
    for (const auto& member : body->children) {
        const Node* m = member.get();
        if (!m) continue;
        if (m->kind == NodeKind::TokenKw && m->keyword_id == KeywordId::Friend) {
            return false;               // an unfolded friend declaration
        }
        // `template<class> friend …` — the modifier list sits one level
        // down, under the TemplateDecl.
        if (m->kind == NodeKind::TemplateDecl) {
            for (const auto& c : m->children) {
                if (c && c->kind == NodeKind::DeclModifierList) {
                    m = c.get();
                    break;
                }
            }
        }
        if (m->kind != NodeKind::DeclModifierList) continue;
        bool is_friend = false;
        const Node* decl = nullptr;
        for (const auto& mod : m->children) {
            if (!mod) continue;
            if (mod->kind == NodeKind::TokenKw) {
                if (mod->keyword_id == KeywordId::Friend) is_friend = true;
                continue;
            }
            decl = mod.get();
        }
        if (!is_friend) continue;
        if (!decl) return false;
        if (decl->kind == NodeKind::ClassDecl) continue;
        if (decl->kind != NodeKind::FuncDecl && decl->kind != NodeKind::FuncDef) {
            return false;
        }
        const Node* name = nullptr;
        for (std::size_t i = 1; i < decl->children.size(); ++i) {
            if (decl->children[i]
                && decl->children[i]->kind == NodeKind::ParamList) {
                name = decl->children[i - 1].get();
                break;
            }
        }
        if (!name) return false;
        if (name->kind == NodeKind::QualifiedName) continue;
        if (name->kind != NodeKind::NameRef || name->text.empty()) return false;
        out.push_back(name->text);
    }
    return true;
}

// The declared name of a namespace-scope function definition, or empty.
std::string_view function_name(const Node& fn) {
    for (std::size_t i = 1; i < fn.children.size(); ++i) {
        if (fn.children[i] && fn.children[i]->kind == NodeKind::ParamList) {
            const Node* name = fn.children[i - 1].get();
            // `template<> int h<int>(int)` — an explicit specialisation
            // is the same function as far as friendship goes.
            if (name && name->kind == NodeKind::TemplateId
                && !name->children.empty()) {
                name = name->children[0].get();
            }
            if (name && name->kind == NodeKind::NameRef) return name->text;
            return {};
        }
    }
    return {};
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
        // An explicit specialisation of a member template:
        // `template<> int C::g<int>(int) {…}`.
        if (c->kind == NodeKind::TemplateId && !c->children.empty()
            && c->children[0]
            && c->children[0]->kind == NodeKind::QualifiedName) {
            return true;
        }
    }
    return false;
}

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;
    // The namespace-scope function whose body is being walked (empty
    // outside one) — matched by NAME against a class's friends.
    mutable std::string_view fn_name_;

    // #2237 — may the current context be judged against `cls`'s access
    // levels? Needs a class body whose friends are all readable, and the
    // enclosing function must not share a name with one of them.
    bool judgeable_against(const Declaration& cls) const {
        if (!cls.ast_node) return false;
        std::vector<std::string_view> friends;
        if (!friend_function_names(*cls.ast_node, friends)) return false;
        for (std::string_view f : friends) {
            if (f == fn_name_) return false;
        }
        return true;
    }

    // The class the object of a member access belongs to (see
    // `object_class`), narrowed further to a class whose access levels can
    // be trusted at face value.
    const Declaration* access_checkable_class(const Node& obj, Scope* s,
                                              bool arrow) const {
        const Declaration* cls = ::object_class(st, obj, s, arrow);
        if (!cls) return nullptr;
        if (!judgeable_against(*cls)) return nullptr;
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
            // A protected STATIC member is reachable from a member or
            // friend of any derived class ([class.access.base]/5;
            // [class.protected] binds only non-static members), and
            // those classes are not enumerated here.
            if (d->access == Declaration::Access::Protected
                && d->is_static_member) {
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

    // #2237 — a QUALIFIED name of a member function, `C::f(…)`,
    // `C<int>::f<…>(…)` or `&C::f`, names the member directly with no
    // object involved, so `check` above never sees it. Same one-sided
    // rule: the qualifier must resolve to a class (or the primary of a
    // class template with no user specialisation, whose members every
    // instance shares) that `judgeable_against` accepts, and EVERY
    // declaration of the name in it must be a PRIVATE function.
    // Protected is not judged: a member or friend of ANY derived class
    // may reach a protected static ([class.access.base]/5), and the
    // classes deriving from it are not enumerated here.
    //
    // Only a call's callee and an address-of operand are judged, never a
    // declarator (`int C::x = 0;`, an explicit instantiation). In a
    // template body the qualifier must be plain names resolving to a
    // non-template class: a template-id there may depend on a parameter,
    // and an access failure of every candidate in a non-dependent name
    // leaves no valid specialisation ([temp.res.general]/6).
    void check_qualified_name(const Node& name, Scope* s) const {
        const bool in_template = s && scope_inside_template(s);
        const Node* qn = &name;
        if (qn->kind == NodeKind::TemplateId) qn = child_at(*qn, 0);
        if (!qn || qn->kind != NodeKind::QualifiedName
            || qn->children.size() < 2) return;
        const Node* member = qn->children.back().get();
        if (member && member->kind == NodeKind::TemplateId) {
            member = child_at(*member, 0);
        }
        if (!member || member->kind != NodeKind::NameRef
            || member->text.empty()) return;
        const Declaration* cls = nullptr;
        bool plain_path = true;
        for (std::size_t i = 0; i + 1 < qn->children.size(); ++i) {
            const Node* c = qn->children[i].get();
            if (!c || c->kind != NodeKind::NameRef || c->text.empty()) {
                plain_path = false;
            }
        }
        if (plain_path) {
            // `C` / `ns::C`: plain names, looked up here.
            LookupRequest req;
            for (std::size_t i = 0; i + 1 < qn->children.size(); ++i) {
                req.path.push_back(qn->children[i]->text);
            }
            req.from_scope = s;
            req.kind = LookupKind::Ordinary;
            LookupResult res = lookup(st, req);
            if (res.is_ambiguous || res.candidates.size() != 1) return;
            cls = res.candidates[0];
            if (!cls || cls->kind != DeclKind::Type || cls->is_template
                || cls->is_dependent) {
                return;
            }
        } else {
            // `C<int>` / `ns::C<int>`: the shared pinned-down resolver,
            // which names the primary.
            if (in_template || qn->children.size() != 2
                || !qn->children[0]) return;
            cls = class_named_by_type(st, *qn->children[0], s);
        }
        if (!cls || !cls->ast_node) return;
        if (cls->is_template && has_user_specialisation(*cls)) return;
        const Scope* members = class_scope_of(*cls);
        if (!members) return;
        if (!judgeable_against(*cls)) return;
        if (cls->name == member->text) return;
        const auto* found = members->find_direct(member->text);
        if (!found || found->empty()) return;
        for (const Declaration* d : *found) {
            if (!d || d->kind != DeclKind::Function) return;
            if (d->access != Declaration::Access::Private) return;
        }
        diag.error(loc_of(*member),
                   "'" + std::string(member->text) + "' is a private member of '"
                       + std::string(cls->name) + "'");
    }

    // A class template whose explicit or partial specialisation may
    // declare the member differently — not judged from the primary.
    bool has_user_specialisation(const Declaration& primary) const {
        return !st.specializations_of(&primary).empty();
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
                if (n.kind == NodeKind::FuncDef) {
                    // The body is judged as THIS function's context
                    // (friendship is by name, see `judgeable_against`).
                    const std::string_view saved = fn_name_;
                    fn_name_ = function_name(n);
                    // An explicit specialisation (its name a template-id)
                    // is access-checked only in its body and default
                    // arguments ([temp.spec.general]/6): the return type
                    // and the template arguments are not.
                    const bool explicit_spec = std::any_of(
                        n.children.begin(), n.children.end(),
                        [](const NodePtr& c) {
                            return c && c->kind == NodeKind::TemplateId;
                        });
                    for (auto& c : n.children) {
                        if (!c) continue;
                        if (explicit_spec && c->kind != NodeKind::Block
                            && c->kind != NodeKind::TryStmt
                            && c->kind != NodeKind::ParamList) {
                            continue;
                        }
                        walk(*c, s);
                    }
                    fn_name_ = saved;
                    return;
                }
                break;
            // #2237 review — `C::~C() {…}` is a member body too.
            case NodeKind::OutOfLineDtorDef:
                return;
            // #2237 review — a static data member DEFINITION
            // (`int C::x = C::f();`): its initialiser is in the class's
            // scope for access ([class.access]/7).
            case NodeKind::VarDecl:
                if (n.children.size() >= 2 && n.children[1]
                    && n.children[1]->kind == NodeKind::QualifiedName) {
                    return;
                }
                break;
            case NodeKind::MemberAccess:
                check(n, s);
                break;
            case NodeKind::CallExpr:
                if (!n.children.empty() && n.children[0]) {
                    check_qualified_name(*n.children[0], s);
                }
                break;
            case NodeKind::UnaryOp:
                if (n.punct_id == PunctuatorId::Amp && n.children.size() == 1
                    && n.children[0]) {
                    check_qualified_name(*n.children[0], s);
                }
                break;
            default:
                break;
        }
        const bool namespace_level = n.kind == NodeKind::Root
                                     || n.kind == NodeKind::NamespaceBody;
        for (auto& c : n.children) {
            if (!c) continue;
            // #2237 review — a bare expression or block directly at
            // namespace scope is an UNFINISHED parse, never a construct:
            // `int* C::p = C::f();` folds to `BinaryOp =` and
            // `enum class C::E : int { A = C::f() };` leaves its body as
            // a Block. Their real context (a static data member, a member
            // enum) is the class's own, so they are not judged. Remove
            // this skip when #2239 folds those shapes.
            if (namespace_level
                && (c->kind == NodeKind::BinaryOp
                    || c->kind == NodeKind::UnaryOp
                    || c->kind == NodeKind::Block)) {
                continue;
            }
            walk(*c, s);
        }
    }
};

}  // namespace

void validate_member_access(SymbolTable& st, Diagnostics& diag, Node& root) {
    Checker ck{st, diag};
    ck.walk(root, &st.root());
}
