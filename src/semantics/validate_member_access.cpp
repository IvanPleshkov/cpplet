#include "semantics/validate_member_access.h"

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/canonical_name.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/lookup.h"
#include "semantics/intrinsics.h"
#include "semantics/object_class.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

using ast_helpers::child_at;   // #1052 D1 — one definition

// #2242 — the access a class grants a member it brought in by a
// using-declaration (`class D : B { using B::g; };` makes `g` private in
// D, [namespace.udecl]/19). The scope builder files the BASE's own
// Declaration in D's scope, carrying the base's access, so the level is
// read off D's body here: the access specifier in force at every
// `using …::name;` of the name. Unspecified when there is none, or when
// two using-declarations of the name disagree.
Declaration::Access using_declaration_access(const Node& cls,
                                             std::string_view name) {
    const Node* body = nullptr;
    for (const auto& c : cls.children) {
        if (c && c->kind == NodeKind::ClassBody) body = c.get();
    }
    if (!body) return Declaration::Access::Unspecified;
    Declaration::Access current = cls.keyword_id == KeywordId::Class
                                      ? Declaration::Access::Private
                                      : Declaration::Access::Public;
    Declaration::Access found = Declaration::Access::Unspecified;
    for (const auto& m : body->children) {
        if (!m) continue;
        if (m->kind == NodeKind::AccessSpec) {
            switch (m->keyword_id) {
                case KeywordId::Public: current = Declaration::Access::Public; break;
                case KeywordId::Private: current = Declaration::Access::Private; break;
                case KeywordId::Protected: current = Declaration::Access::Protected; break;
                default: break;
            }
            continue;
        }
        if (m->kind != NodeKind::UsingDecl || m->children.empty()) continue;
        const Node* q = m->children[0].get();
        if (!q || q->kind != NodeKind::QualifiedName || q->children.empty()) {
            continue;
        }
        const Node* leaf = q->children.back().get();
        if (!leaf || (leaf->kind == NodeKind::OperatorName
            ? canonical::operator_function_name(*leaf) : std::string(leaf->text)) != name) continue;
        if (found != Declaration::Access::Unspecified && found != current) {
            return Declaration::Access::Unspecified;
        }
        found = current;
    }
    return found;
}

// #2237 — the names of the namespace-scope FUNCTIONS a class befriends
// ([class.friend]), the only contexts outside the class this pass walks
// that may still reach its private members: a friend CLASS's members
// are class bodies or out-of-line member definitions, which `walk`
// skips anyway. Bases do not matter either: every check below reads the
// class's OWN declarations of the name, which hide an inherited one —
// and a using-declaration's entry (whose Declaration is the BASE's,
// carrying the base's access) is judged by the using-declaration's own
// access (`using_declaration_access`). False when the class has no body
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
        // `friend int ns::f();` / `friend int ::g();` — recorded by its
        // LEAF name, so a same-named function elsewhere is only ever
        // left unjudged, never judged wrongly. (A friend member of
        // another class, `friend int Y::m();`, lands here too: its
        // out-of-line definition is skipped by `walk` anyway.)
        if (name->kind == NodeKind::QualifiedName && !name->children.empty()) {
            name = name->children.back().get();
            if (!name) return false;
        }
        if (name->kind != NodeKind::NameRef || name->text.empty()) return false;
        out.push_back(name->text);
    }
    return true;
}

}  // namespace

// #2240 review — does the class declare a friend of ANY shape (function,
// class, template, or an unfolded `friend …` token)? The constraint
// evaluator gives no verdict for such a class and the validator keeps
// judging it; the two must ask the SAME question (declared in the
// header since #2964: the special-member synthesis asks it too).
namespace {
// The declaration with its specifiers, below a template head too; null for another form.
const Node* modifiers_of(const Node& member) {
    if (member.kind == NodeKind::DeclModifierList) return &member;
    if (member.kind != NodeKind::TemplateDecl) return nullptr;
    for (const auto& c : member.children)
        if (c && c->kind == NodeKind::DeclModifierList) return c.get();
    return nullptr;
}
}  // namespace
bool class_has_any_friend(const Node& cls) {
    std::vector<std::string_view> friends;
    if (!friend_function_names(cls, friends) || !friends.empty()) return true;
    for (const auto& c : cls.children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& m : c->children) {
            const Node* d = m.get();
            if (d) d = modifiers_of(*d);
            if (!d) continue;
            for (const auto& mod : d->children) {
                if (mod && mod->kind == NodeKind::TokenKw
                    && mod->keyword_id == KeywordId::Friend) {
                    return true;            // a friend class
                }
            }
        }
    }
    return false;
}

namespace {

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

// #2237 — what a QUALIFIED member-function name, `C::f`, `ns::C::f`,
// `C<int>::f<…>` (optionally under a template-id), provably names when
// every declaration of the member in the class is a function. Access is
// checked separately so qualified calls with an explicit receiver share
// this same target resolution. The qualifier must resolve to one class, or
// to the primary of a class template with no user specialisation, whose
// members every instance shares. `allow_template_id` = false refuses a
// template-id qualifier, which may depend on a template parameter. The
// caller still decides whether the CONTEXT may reach a private member.
struct QualifiedFunctionTarget {
    const Declaration* cls = nullptr;
    const Node* member = nullptr;
    const Scope* members = nullptr;
};

bool qualified_function_target(SymbolTable& st, const Node& name,
                              const Scope* s, bool allow_template_id,
                              QualifiedFunctionTarget& out, bool use_pins = false) {
    const auto parts = ast_helpers::member_function_name(name);
    const Node* qn = parts.qualified;
    const Node* member = parts.leaf;
    if (!qn || !member || member->kind != NodeKind::NameRef
        || member->text.empty()) return false;
    const Declaration* cls = nullptr;
    bool plain_path = true;
    for (std::size_t i = 0; i + 1 < qn->children.size(); ++i) {
        const Node* c = qn->children[i].get();
        if (!c || c->kind != NodeKind::NameRef || c->text.empty()) {
            plain_path = false;
        }
    }
    if (use_pins) {
        // #2240 review — after substitution the qualifier is the bound
        // ARGUMENT (`T::p` → `X::p`, pinned to the right `X`); spelling
        // it back to text and looking it up again from the definition
        // scope found a DIFFERENT `X` there. So the chain is resolved
        // left to right from the pins: a pinned component is taken as
        // pinned, an unpinned one is a member of the component before it
        // (`C::In::p` pins only `C`), and an unpinned FIRST component is
        // a name written in the definition context, looked up from there.
        const Declaration* cur = nullptr;
        for (std::size_t k = 0; k + 1 < qn->children.size(); ++k) {
            const Node* c = qn->children[k].get();
            if (!c) return false;
            const Node* nm = c;
            const bool tid = c->kind == NodeKind::TemplateId;
            if (tid) {
                if (!allow_template_id) return false;
                nm = child_at(*c, 0);
                if (nm && nm->kind == NodeKind::QualifiedName
                    && !nm->children.empty()) {
                    nm = nm->children.back().get();
                }
            }
            if (!nm || nm->kind != NodeKind::NameRef || nm->text.empty()) {
                return false;
            }
            const Declaration* d = nm->resolved_decl;
            // `::Out::p`: the head's pin can name a NAMESPACE-local `Out`
            // (the resolver ignores the leading `::` there), so a
            // global-qualified head is looked up from the global scope.
            const bool global_head = k == 0 && qn->is_global_qualified;
            if (global_head) d = nullptr;
            if (!d) {
                if (cur) {
                    const Scope* in = cur->kind == DeclKind::Type
                        ? class_scope_of(*cur) : cur->introduced_scope;
                    if (!in) return false;
                    const auto* f = in->find_direct(nm->text);
                    if (!f || f->size() != 1) return false;
                    d = (*f)[0];
                } else if (k == 0 && !tid) {
                    LookupRequest req;
                    req.path.push_back(nm->text);
                    req.from_scope = global_head ? &st.root()
                                                 : const_cast<Scope*>(s);
                    req.kind = LookupKind::Ordinary;
                    LookupResult res = lookup(st, req);
                    if (res.is_ambiguous || res.candidates.size() != 1) {
                        return false;
                    }
                    d = res.candidates[0];
                } else {
                    return false;
                }
            }
            if (!d || d->is_dependent
                || (d->kind != DeclKind::Type && d->kind != DeclKind::Namespace)) {
                return false;
            }
            // A template named without arguments, or a template-id
            // component that is not a template: not pinned down.
            if (d->kind == DeclKind::Type && d->is_template != tid) return false;
            cur = d;
        }
        cls = cur;
        if (!cls || cls->kind != DeclKind::Type) return false;
    } else if (plain_path) {
        // `C` / `ns::C`: plain names, looked up here — from the global
        // scope for `::C` ([basic.lookup.qual]).
        LookupRequest req;
        for (std::size_t i = 0; i + 1 < qn->children.size(); ++i) {
            req.path.push_back(qn->children[i]->text);
        }
        req.from_scope = qn->is_global_qualified ? &st.root()
                                                 : const_cast<Scope*>(s);
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (res.is_ambiguous || res.candidates.size() != 1) return false;
        cls = res.candidates[0];
        if (!cls || cls->kind != DeclKind::Type || cls->is_template
            || cls->is_dependent) {
            return false;
        }
    } else {
        // `C<int>` / `ns::C<int>`: the shared pinned-down resolver,
        // which names the primary.
        if (!allow_template_id || qn->children.size() != 2
            || !qn->children[0]) return false;
        cls = class_named_by_type(st, *qn->children[0],
                                  const_cast<Scope*>(s));
    }
    if (!cls || !cls->ast_node) return false;
    // A class template whose explicit or partial specialisation may
    // declare the member differently is not judged from the primary.
    if (cls->is_template && !st.specializations_of(cls).empty()) return false;
    const Scope* members = class_scope_of(*cls);
    if (!members) return false;
    if (cls->name == member->text) return false;
    const auto* found = members->find_direct(member->text);
    if (!found || found->empty()) return false;
    for (const Declaration* d : *found) {
        if (!d || d->kind != DeclKind::Function) return false;
    }
    out.cls = cls;
    out.member = member;
    out.members = members;
    return true;
}

Declaration::Access qualified_function_access(const QualifiedFunctionTarget& target,
                                               const Declaration& member) {
    if (member.is_using_decl || member.owning_scope != target.members) {
        return using_declaration_access(*target.cls->ast_node, target.member->text);
    }
    return member.access;
}

bool private_qualified_target(SymbolTable& st, const Node& name,
                              const Scope* s, bool allow_template_id,
                              QualifiedFunctionTarget& out, bool use_pins = false) {
    if (!qualified_function_target(st, name, s, allow_template_id, out, use_pins))
        return false;
    const auto* found = out.members->find_direct(out.member->text);
    for (const Declaration* d : *found) {
        if (qualified_function_access(out, *d) != Declaration::Access::Private)
            return false;
    }
    return true;
}

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;
    // The namespace-scope function whose body is being walked (empty
    // outside one) — matched by NAME against a class's friends.
    mutable std::string_view fn_name_;
    // > 0 inside a function BODY (a Block / function-try-block). In a
    // template only a body is judged: a signature (`-> decltype(C::p(t))`)
    // is a substitution context, where compilers treat an access failure
    // as SFINAE.
    mutable int body_depth_ = 0;
    // > 0 inside a requires-expression in a template (#2240).
    mutable int requires_in_template_ = 0;
    struct Friends {
        bool readable = false;
        std::vector<std::string_view> names;
    };
    mutable std::unordered_map<const Declaration*, Friends> friends_;

    // #2237 — may the current context be judged against `cls`'s access
    // levels? Needs a class body whose friends are all readable, and the
    // enclosing function must not share a name with one of them.
    bool judgeable_against(const Declaration& cls) const {
        if (!cls.ast_node) return false;
        auto it = friends_.find(&cls);
        if (it == friends_.end()) {
            Friends f;
            f.readable = friend_function_names(*cls.ast_node, f.names);
            it = friends_.emplace(&cls, std::move(f)).first;
        }
        if (!it->second.readable) return false;
        for (std::string_view f : it->second.names) {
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

    // This walker omits member bodies. For an explicit receiver, friends
    // of any class on the base graph could still make non-public access
    // legal, so diagnose only an entirely unprivileged outside context.
    bool hierarchy_judgeable(const Declaration* cls, int depth = 0) const {
        if (!cls || depth > 16 || !judgeable_against(*cls)) return false;
        for (const Declaration* base : cls->bases) {
            if (!hierarchy_judgeable(base, depth + 1)) return false;
        }
        return true;
    }

    void check_qualified_access(const Node& obj, const Node& member,
                                 Scope* s, bool arrow) const {
        if (requires_in_template_ > 0) return;
        const bool in_template = s && scope_inside_template(s);
        if (in_template && body_depth_ == 0) return;
        QualifiedFunctionTarget target;
        if (!qualified_function_target(st, member, s, !in_template, target)) return;
        const Declaration* receiver = object_class_or_template(st, obj, s, arrow);
        if (!receiver || (receiver->is_template
                          && !st.specializations_of(receiver).empty())
            || !hierarchy_judgeable(receiver) || !judgeable_against(*target.cls)) return;
        const auto* found = target.members->find_direct(target.member->text);
        bool any_static = false;
        for (const Declaration* d : *found) any_static = any_static || d->is_static_member;
        // A global class name avoids the inaccessible injected base name,
        // and a static call performs no derived-to-base object conversion.
        // Before overload selection, one static candidate prevents proof.
        const bool global_static = any_static && is_global_qualified_name(member);
        if (!global_static && semantics::base_provably_inaccessible(receiver, target.cls)) {
            diag.error(loc_of(member), "qualified member names an inaccessible base");
            return;
        }
        Declaration::Access level = Declaration::Access::Unspecified;
        for (const Declaration* d : *found) {
            level = qualified_function_access(target, *d);
            if (level != Declaration::Access::Private
                && level != Declaration::Access::Protected) return;
            if (level == Declaration::Access::Protected && d->is_static_member) return;
        }
        const char* access = level == Declaration::Access::Private ? "private" : "protected";
        diag.error(loc_of(*target.member), "'" + std::string(target.member->text)
            + "' is a " + access + " member of '" + std::string(target.cls->name) + "'");
    }

    void check(const Node& access, Scope* s) const {
        const bool arrow = access.punct_id == PunctuatorId::Arrow;
        if (!arrow && access.punct_id != PunctuatorId::Dot) return;
        const Node* obj = child_at(access, 0);
        const Node* member = child_at(access, 1);
        if (!obj || !member) return;
        if (ast_helpers::member_function_name(*member).qualified) {
            check_qualified_access(*obj, *member, s, arrow);
            return;
        }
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
            // A using-declaration's entry is the BASE's Declaration, with
            // the base's access; its access in this class is the
            // using-declaration's own (#2242).
            Declaration::Access access = d->access;
            if (d->is_using_decl || d->owning_scope != cls->introduced_scope) {
                access = using_declaration_access(*cls->ast_node, member->text);
            }
            if (access != Declaration::Access::Private
                && access != Declaration::Access::Protected) {
                return;
            }
            // A protected STATIC member is reachable from a member or
            // friend of any derived class ([class.access.base]/5;
            // [class.protected] binds only non-static members), and
            // those classes are not enumerated here.
            if (access == Declaration::Access::Protected
                && d->is_static_member) {
                return;
            }
            level = access;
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
        if (in_template && body_depth_ == 0) return;
        QualifiedFunctionTarget t;
        if (!private_qualified_target(st, name, s, !in_template, t)) return;
        // A requirement the constraint evaluator DECIDES is its (`false`):
        // the same chain resolution it runs (no pins exist yet, so it is
        // the written-name walk) and the same friend question. Anything it
        // cannot decide — a nested class inherited from a base, an alias
        // component — stays judged here.
        if (requires_in_template_ > 0) {
            QualifiedFunctionTarget e;
            if (private_qualified_target(st, name, s, /*allow_template_id=*/true,
                                         e, /*use_pins=*/true)
                && !class_has_any_friend(*e.cls->ast_node)) {
                return;
            }
        }
        if (!judgeable_against(*t.cls)) return;
        diag.error(loc_of(*t.member),
                   "'" + std::string(t.member->text) + "' is a private member of '"
                       + std::string(t.cls->name) + "'");
    }

    // A function's own children, judged in ITS context (friendship is by
    // name, see `judgeable_against`); its body raises `body_depth_`.
    void walk_function(Node& fn, Scope* s) const {
        const std::string_view saved = fn_name_;
        fn_name_ = function_name(fn);
        for (auto& c : fn.children) {
            if (!c) continue;
            const bool body = c->kind == NodeKind::Block
                              || c->kind == NodeKind::TryStmt;
            if (body) ++body_depth_;
            walk(*c, s);
            if (body) --body_depth_;
        }
        fn_name_ = saved;
    }

    // [temp.spec.general]/6 — in an explicit specialisation or explicit
    // instantiation, access is checked only in a function body, a
    // default argument and an initialiser: never in the declarator,
    // parameter types, return type or template arguments.
    void walk_exempt_declaration(Node& d, Scope* outer) const {
        Scope* s = st.scope_for(&d);
        if (!s) s = outer;
        if (d.kind == NodeKind::DeclModifierList && !d.children.empty()) {
            if (d.children.back()) walk_exempt_declaration(*d.children.back(), s);
            return;
        }
        if (d.kind == NodeKind::FuncDef || d.kind == NodeKind::FuncDecl) {
            if (defines_a_member_out_of_line(d)) return;
            const std::string_view saved = fn_name_;
            fn_name_ = function_name(d);
            for (auto& c : d.children) {
                if (!c) continue;
                if (c->kind == NodeKind::Block || c->kind == NodeKind::TryStmt) {
                    ++body_depth_;
                    walk(*c, s);
                    --body_depth_;
                } else if (c->kind == NodeKind::ParamList) {
                    for (auto& p : c->children) {
                        // A default argument: the ParamDecl's 3rd slot.
                        if (p && p->kind == NodeKind::ParamDecl
                            && p->children.size() >= 3 && p->children[2]) {
                            ++body_depth_;      // judged, even in a template
                            walk(*p->children[2], s);
                            --body_depth_;
                        }
                    }
                }
            }
            fn_name_ = saved;
            return;
        }
        if (d.kind == NodeKind::VarDecl) {
            if (d.children.size() >= 2 && d.children[1]
                && d.children[1]->kind == NodeKind::QualifiedName) {
                return;                 // a static data member's
            }
            ++body_depth_;              // an initialiser is judged
            for (std::size_t i = 2; i < d.children.size(); ++i) {
                if (d.children[i]) walk(*d.children[i], s);
            }
            --body_depth_;
        }
        // Anything else (a class specialisation, …) is not judged.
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
            case NodeKind::RequiresExpr: {
                // #2240 — in a template, the constraint evaluator answers
                // such a requirement `false` from its definition context —
                // except for a class with friends, which it leaves to this
                // pass (`requires_in_template_`). Outside a template an
                // unsatisfiable requirement is ill-formed.
                const bool in_tpl = s && scope_inside_template(s);
                if (in_tpl) ++requires_in_template_;
                ++body_depth_;
                for (auto& c : n.children) {
                    if (c) walk(*c, s);
                }
                --body_depth_;
                if (in_tpl) --requires_in_template_;
                return;
            }
            case NodeKind::TemplateDecl: {
                const Node* params = child_at(n, 0);
                Node* inner = n.children.empty() ? nullptr
                                                 : n.children.back().get();
                if (params && params->kind == NodeKind::TemplateParamList
                    && params->children.empty()) {
                    // `template<>` — an explicit specialisation.
                    if (inner) walk_exempt_declaration(*inner, s);
                    return;
                }
                // The template's parameter list (default template
                // arguments) is in the declared function's context too.
                const Node* d = inner;
                while (d && d->kind == NodeKind::DeclModifierList
                       && !d->children.empty()) {
                    d = d->children.back().get();
                }
                const std::string_view saved = fn_name_;
                const bool function_template =
                    d && (d->kind == NodeKind::FuncDef
                          || d->kind == NodeKind::FuncDecl)
                    && !defines_a_member_out_of_line(*d);
                if (function_template) fn_name_ = function_name(*d);
                for (auto& c : n.children) {
                    if (!c) continue;
                    // #2242 — a function template's default template
                    // arguments are judged like its body: `template<int N =
                    // C::p()> int g();` from a non-friend is ill-formed. A
                    // class template's are not (a friend CLASS may own them,
                    // and friend classes are not enumerated).
                    const bool defaults = function_template
                        && c->kind == NodeKind::TemplateParamList;
                    if (defaults) ++body_depth_;
                    walk(*c, s);
                    if (defaults) --body_depth_;
                }
                fn_name_ = saved;
                return;
            }
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
                if (defines_a_member_out_of_line(n)) return;
                walk_function(n, s);
                return;
            case NodeKind::CtorDef:
            case NodeKind::DtorDef:
                if (defines_a_member_out_of_line(n)) return;
                break;
            // #2237 review — `C::~C() {…}` is a member body too.
            case NodeKind::OutOfLineDtorDef:
                return;
            // #2239 — `enum class C::E : int { A = C::f() };` defines a
            // member enum: its enumerator initialisers are in C's scope.
            case NodeKind::EnumDecl: {
                const Node* nm = ast_helpers::enum_decl_parts(n).name;
                if (nm && nm->kind == NodeKind::QualifiedName) return;
                break;
            }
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
        bool after_template_kw = false;
        bool judge_loose_body = true;
        for (auto& c : n.children) {
            if (!c) continue;
            if (namespace_level) {
                // `template int h<…>(…);` — an explicit instantiation
                // stays a bare `template` keyword before its declaration.
                if (c->kind == NodeKind::TokenKw
                    && c->keyword_id == KeywordId::Template) {
                    after_template_kw = true;
                    judge_loose_body = true;
                    continue;
                }
                // An unfolded template declaration leaves its parameter
                // list loose: `template<>` (empty — an explicit
                // specialisation, whose body is still judged) or a
                // primary's (nothing of it is judged).
                if (c->kind == NodeKind::TemplateParamList) {
                    after_template_kw = true;
                    judge_loose_body = c->children.empty();
                    continue;
                }
                if (after_template_kw) {
                    // A folded declaration is one sibling; an unfolded one
                    // (`template<> R h<A>(T q, int y [[attr]]) {…}` stays
                    // loose tokens) runs to its `;` or its body, and only
                    // the body is judged.
                    if (c->kind == NodeKind::FuncDef || c->kind == NodeKind::FuncDecl
                        || c->kind == NodeKind::VarDecl
                        || c->kind == NodeKind::DeclModifierList
                        || c->kind == NodeKind::TemplateDecl) {
                        after_template_kw = false;
                        walk_exempt_declaration(*c, s);
                        continue;
                    }
                    if (c->kind == NodeKind::Block) {
                        after_template_kw = false;
                        if (judge_loose_body) {
                            ++body_depth_;
                            walk(*c, s);
                            --body_depth_;
                        }
                        continue;
                    }
                    if (c->kind == NodeKind::TokenPunct
                        && c->punct_id == PunctuatorId::Semicolon) {
                        after_template_kw = false;
                    }
                    continue;
                }
                // #2237 review / #2239 — a bare expression or block left
                // directly at namespace scope is an UNFINISHED parse:
                // `int C::a = C::f(), C::b = C::f();`, `int (*C::p)() =
                // &C::f;`, an out-of-line function returning a function
                // pointer. Its real context is usually the class's own,
                // so it is not judged until those shapes fold.
                if (c->kind == NodeKind::BinaryOp
                    || c->kind == NodeKind::UnaryOp
                    || c->kind == NodeKind::Block) {
                    continue;
                }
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

namespace {
// `ft` for the instance `ft<int>`, `H` for `n::H<int>`.
std::string_view name_in_key(std::string_view key) {
    std::size_t from = 0, to = key.size();
    int depth = 0;
    for (std::size_t i = 0; i < key.size(); ++i) {
        if (key[i] == '<' && depth++ == 0) to = i;
        else if (key[i] == '>') --depth;
        else if (key[i] == ':' && depth == 0) from = i + 1, to = key.size();
    }
    return key.substr(from, to - from);
}
}  // namespace
std::string_view declared_class_name(const Declaration& cls) {
    return name_in_key((cls.specialization_of ? *cls.specialization_of : cls).name);
}

namespace {
// The late reader also sees member/closure bodies. Until their complete
// friendship and protected-object relation is known, they are not judged.
// One class, or a class template and an instance of it: the scope a template's member was
// written in may be the template's own.
bool may_be_one_class(const Declaration& a, const Declaration& b) {
    return &a == &b || ((a.is_template || b.is_template) && declared_class_name(a) == declared_class_name(b));
}
bool known_unrelated_context(const Declaration* context, const Declaration* cls, int depth = 0) {
    if (!context || depth > 16 || may_be_one_class(*context, *cls)) return false;
    for (const Declaration* base : context->bases)
        if (!known_unrelated_context(base, cls, depth + 1)) return false;
    return true;
}
// The name that a class or a function declaration gives; null for another form.
const Node* name_declared_by(const Node& n) {
    if (n.kind == NodeKind::ClassDecl || n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl
        || n.kind == NodeKind::DtorDef || n.kind == NodeKind::DtorDecl || n.kind == NodeKind::OutOfLineDtorDef)
        return child_at(n, 0);
    if (n.kind != NodeKind::FuncDef && n.kind != NodeKind::FuncDecl) return nullptr;
    for (std::size_t i = 1; i < n.children.size(); ++i)
        if (n.children[i] && n.children[i]->kind == NodeKind::ParamList) return n.children[i - 1].get();
    return nullptr;
}
// A class or a function around a use; `cls` is null where the name alone is known.
struct Around {
    std::string_view name;
    const Declaration* cls;
};
// Adds the names of what a template head or a function scope declares, `C` and `f` for the
// definition of `C::f`; false when unreadable. A concept, a variable or an alias is never a friend.
bool names_a_friend_declaration_needs(const Node* n, std::vector<Around>& out) {
    if (n && n->kind == NodeKind::TemplateDecl) n = template_wrapped_decl(*n);
    while (n && n->kind == NodeKind::DeclModifierList)
        n = n->children.empty() ? nullptr : n->children.back().get();
    if (!n) return false;
    if (n->kind == NodeKind::ConceptDecl || n->kind == NodeKind::VarDecl
        || n->kind == NodeKind::UsingAliasDecl || n->kind == NodeKind::RequiresExpr || n->kind == NodeKind::LambdaExpr) return true;
    const std::function<bool(const Node*)> add = [&](const Node* part) {
        if (part && part->kind == NodeKind::TemplateId && !part->children.empty()) part = part->children[0].get();
        if (!part) return false;
        if (part->kind == NodeKind::QualifiedName)
            return std::all_of(part->children.begin(), part->children.end(),
                               [&](const NodePtr& c) { return add(c.get()); });
        if (part->kind != NodeKind::NameRef || part->text.empty()
            || part->text.substr(0, 8) == "operator") return false;
        out.push_back({name_in_key(part->text), nullptr});
        return true;
    };
    return add(name_declared_by(*n));
}
bool mentions_name(const Node& n, std::string_view name) {
    return (n.kind == NodeKind::NameRef && n.text == name)
        || std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && mentions_name(*c, name); });
}
// What the alias that `n` names stands for, for an alias template with its parameters in place;
// null when `n` is no alias.
const Node* target_of_alias(const Node& n) {
    const Node* d = n.resolved_decl ? n.resolved_decl->ast_node.get() : nullptr;
    if (d && d->kind == NodeKind::TemplateDecl) d = template_wrapped_decl(*d);
    return d ? ast_helpers::alias_target_of(*d) : nullptr;
}
// Two template arguments that cannot be the same one ([temp.type]/1), read without a symbol
// table; false when unsure.
bool surely_other_arguments(const Node* a, const Node* b, int depth);
bool surely_other_argument(const Node* a, const Node* b, int depth) {
    struct Side {
        const Node* node;
        bool is_const = false, is_volatile = false, is_reference = false, is_lvalue = false;
        const Declaration* cls = nullptr;
        const Node* args = nullptr;
    };
    Side sides[2] = {{a}, {b}};
    for (Side& s : sides) {
        for (int hops = 0; ; ++hops) {
            if (!s.node || hops > 16) return false;
            if (s.node->kind == NodeKind::QualifiedType) {
                (s.node->keyword_id == KeywordId::Volatile ? s.is_volatile : s.is_const) = true;
                s.node = child_at(*s.node, 0);
            } else if (s.node->kind == NodeKind::ReferenceType) {
                s.is_reference = true;                    // `&` and `&&` collapse to `&`
                s.is_lvalue = s.is_lvalue || s.node->punct_id != PunctuatorId::LogicalAnd;
                s.is_const = s.is_volatile = false;
                s.node = child_at(*s.node, 0);
            } else if (const Node* const target = target_of_alias(*s.node)) {
                s.node = target;
            } else {
                break;
            }
        }
        const bool id = s.node->kind == NodeKind::TemplateId;
        const Node* const name = id ? child_at(*s.node, 0) : s.node;
        if (name && (name->kind == NodeKind::NameRef || name->kind == NodeKind::QualifiedName)) {
            s.cls = name->resolved_decl;
            if (!s.cls || s.cls->kind != DeclKind::Type || declared_class_name(*s.cls).empty()
                || target_of_alias(*name)) return false;
            s.args = id ? child_at(*s.node, 1) : s.cls->is_template ? nullptr : s.cls->specialization_args.get();
        } else if (s.node->kind == NodeKind::ArrayType || s.node->kind == NodeKind::FunctionType) {
            s.is_const = s.is_volatile = false;           // may be written on the element
        } else if (s.node->kind != NodeKind::BuiltinType && s.node->kind != NodeKind::PointerType
                   && s.node->kind != NodeKind::IntegerLit) {
            return false;
        }
    }
    const Side& x = sides[0];
    const Side& y = sides[1];
    if (x.is_const != y.is_const || x.is_volatile != y.is_volatile || x.is_reference != y.is_reference
        || x.is_lvalue != y.is_lvalue || !x.cls != !y.cls) return true;
    if (x.cls)
        return declared_class_name(*x.cls) != declared_class_name(*y.cls)
            || surely_other_arguments(x.args, y.args, depth + 1);
    if (x.node->kind != y.node->kind) return true;
    if (x.node->kind == NodeKind::IntegerLit) return x.node->int_value != y.node->int_value;
    if (x.node->kind == NodeKind::PointerType)
        return surely_other_argument(child_at(*x.node, 0), child_at(*y.node, 0), depth + 1);
    if (x.node->kind != NodeKind::BuiltinType) return false;
    return x.node->keyword_id != y.node->keyword_id
        || builtin_identity_modifiers(x.node->keyword_id, x.node->type_modifiers)
               != builtin_identity_modifiers(y.node->keyword_id, y.node->type_modifiers);
}
bool surely_other_arguments(const Node* a, const Node* b, int depth) {
    if (!a || !b || depth > 8) return false;
    for (std::size_t i = 0; i < a->children.size() && i < b->children.size(); ++i)
        if (surely_other_argument(a->children[i].get(), b->children[i].get(), depth)) return true;
    return false;
}
// The class or the function that a friend declaration names, `H<long>` or `C::f`, may be one of
// those around the use ([class.friend]/1-2, [temp.friend]/1).
bool may_name_one(const Node& who, const std::vector<Around>& around, int depth = 0) {
    if (depth > 16) return true;
    if (const Node* const target = target_of_alias(who)) return may_name_one(*target, around, depth + 1);
    switch (who.kind) {
    case NodeKind::QualifiedType:
        return who.children.empty() || !who.children[0] || may_name_one(*who.children[0], around, depth + 1);
    case NodeKind::BuiltinType: case NodeKind::PointerType: case NodeKind::ReferenceType:
    case NodeKind::ArrayType: case NodeKind::FunctionType: case NodeKind::MemberPointerType:
        return false;                      // `friend T;` is ignored where T is no class ([class.friend]/3)
    default: break;
    }
    const bool id = who.kind == NodeKind::TemplateId;
    const Node* leaf = id ? child_at(who, 0) : &who;
    const Node* args = id ? child_at(who, 1) : nullptr;
    if (leaf && leaf->kind == NodeKind::QualifiedName) {
        for (std::size_t i = 0; i + 1 < leaf->children.size(); ++i)
            if (leaf->children[i] && leaf->children[i]->kind == NodeKind::TemplateId
                && !may_name_one(*leaf->children[i], around, depth + 1)) return false;
        const Node* const last = leaf->children.empty() ? nullptr : leaf->children.back().get();
        if (last && last->kind == NodeKind::TemplateId) return may_name_one(*last, around, depth + 1);
        if (!last || !leaf->resolved_decl) leaf = last;
    }
    if (!leaf) return true;
    if (leaf->kind == NodeKind::OperatorName) return false;       // is no name of a readable scope
    if (const Node* const target = id ? target_of_alias(*leaf) : nullptr)
        return may_name_one(*target, around, depth + 1);
    const Declaration* const named = leaf->resolved_decl;
    if (named && named->kind != DeclKind::Type && named->kind != DeclKind::Function) return true;
    const bool is_class = named && named->kind == DeclKind::Type;
    if (!is_class && leaf->kind != NodeKind::NameRef) return true;
    const std::string_view name = is_class ? declared_class_name(*named) : leaf->text;
    if (!args && is_class && !named->is_template) args = named->specialization_args;
    // The definition of `C::f` gives `C` by name beside the class itself.
    const bool by_class = std::any_of(around.begin(), around.end(),
                                      [&](const Around& a) { return a.cls && a.name == name; });
    return std::any_of(around.begin(), around.end(), [&](const Around& a) {
        return a.name == name && (a.cls || !by_class)
            && !(a.cls && !a.cls->is_template && surely_other_arguments(args, a.cls->specialization_args, 0));
    });
}
}  // namespace
namespace {
// The scope that a closure is written in, null for the class of no lambda.
const Scope* written_in(const Scope& closure) {
    return closure.lambda_enclosing ? closure.lambda_enclosing : closure.lambda_site;
}
}  // namespace
// See validate_member_access.h.
bool may_be_a_friend(const Node& cls, const Scope* from) {
    if (!class_has_any_friend(cls)) return false;
    std::vector<Around> around;
    for (const Scope* s = from; s; s = written_in(*s) ? written_in(*s) : s->parent) {
        // The class of a lambda and its call operator have no name for a friend declaration.
        const Scope* of = s;
        while (of && (of->kind == ScopeKind::Function || of->kind == ScopeKind::TemplateParams)) of = of->parent;
        if (of && written_in(*of)) continue;
        switch (s->kind) {
        case ScopeKind::Global: case ScopeKind::Namespace: case ScopeKind::Block:
            continue;
        case ScopeKind::TemplateParams: case ScopeKind::Function: {
            if (!names_a_friend_declaration_needs(s->ast_node, around)) return true;
            continue;
        }
        case ScopeKind::Class:
            if (!s->owning_decl || s->owning_decl->name.empty()) return true;
            around.push_back({declared_class_name(*s->owning_decl), s->owning_decl});
            continue;
        default:
            return true;
        }
    }
    for (const auto& body : cls.children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (std::size_t i = 0; i < body->children.size(); ++i) {
            const Node* const member = body->children[i].get();
            if (!member) continue;
            if (member->kind == NodeKind::TokenKw && member->keyword_id == KeywordId::Friend) {
                // `friend X;` is no declaration to the parser: the tokens stand in the class body.
                const Node* who = child_at(*body, i + 1);
                std::size_t end_at = i + 2;
                if (who && who->kind == NodeKind::TokenKw
                    && (who->keyword_id == KeywordId::Struct || who->keyword_id == KeywordId::Class
                        || who->keyword_id == KeywordId::Union)) who = child_at(*body, end_at++);
                const Node* const end = child_at(*body, end_at);
                if (!who || ((who->kind == NodeKind::NameRef || who->kind == NodeKind::QualifiedName)
                             && !who->resolved_decl)
                    || !end || end->kind != NodeKind::TokenPunct || end->punct_id != PunctuatorId::Semicolon
                    || may_name_one(*who, around)) return true;
                continue;
            }
            const Node* const d = modifiers_of(*member);
            if (!d || std::none_of(d->children.begin(), d->children.end(), [](const NodePtr& c) {
                       return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Friend;
                   })) continue;
            const Node* const declared = child_at(*d, d->children.size() - 1);
            const Node* who = declared ? name_declared_by(*declared) : nullptr;
            if (declared && (declared->kind == NodeKind::NameRef || declared->kind == NodeKind::QualifiedName
                             || declared->kind == NodeKind::TemplateId)) who = declared;
            if (who ? may_name_one(*who, around)
                    : std::any_of(around.begin(), around.end(),
                                  [&](const Around& a) { return mentions_name(*member, a.name); })) return true;
        }
    }
    return false;
}
namespace {
// `from` is in no member (nor in a nested class) and no friend of `cls`.
bool outside_class(const Declaration& cls, const Scope* from, int depth = 0) {
    if (!cls.ast_node || depth > 16 || may_be_a_friend(*cls.ast_node, from)) return false;
    for (const Scope* s = from; s; s = s->parent) {
        if (s->kind == ScopeKind::Class && (!s->owning_decl || may_be_one_class(*s->owning_decl, cls)))
            return false;
        if (written_in(*s) && !outside_class(cls, written_in(*s), depth + 1)) return false;
    }
    return true;
}
// With `strict` a class derived from `cls` has no access: a protected non-static member is
// used through an object of the deriving class ([class.protected]/1).
bool unprivileged_context(const Declaration* cls, const Scope* from, int depth = 0,
                          bool strict = false) {
    if (!cls || !cls->ast_node || depth > 16
        || may_be_a_friend(*cls->ast_node, from)) return false;
    for (const Scope* s = from; s; s = s->parent) {
        if (s->kind == ScopeKind::Class
            && !(strict ? s->owning_decl && !may_be_one_class(*s->owning_decl, *cls)
                        : known_unrelated_context(s->owning_decl, cls))) return false;
        if (written_in(*s)
            && !unprivileged_context(cls, written_in(*s), depth + 1, strict)) return false;
    }
    for (const Declaration* base : cls->bases)
        if (!unprivileged_context(base, from, depth + 1, strict)) return false;
    return true;
}
}  // namespace

bool base_access_provably_invalid(const Declaration* derived,
    const Declaration* base, const Scope* from) {
    if (semantics::base_provably_ambiguous(derived, base)) return true;
    return unprivileged_context(derived, from)
        && semantics::base_provably_inaccessible(derived, base);
}

bool selected_member_provably_inaccessible(SymbolTable& st, const Node& access,
    const Declaration& member, const Scope* from) {
    if (access.kind != NodeKind::MemberAccess || access.children.empty()
        || !access.children[0] || !member.owning_scope
        || member.owning_scope->kind != ScopeKind::Class) return false;
    // `p->~T()`: the type name was checked where it was written, not where a template uses it.
    if (member.kind != DeclKind::Function && member.kind != DeclKind::Variable) return false;
    // An explicit base qualifier names that base's member, irrespective of
    // a hiding using-declaration on the receiver. The PRE validator owns it.
    if (access.children.size() > 1 && access.children[1]
        && ast_helpers::member_function_name(*access.children[1]).qualified) return false;
    NodePtr object = infer_type(*access.children[0], st, from, st.instance_registry());
    const Node* type = object.get();
    type = peel_type_alias_chain(type, st, from, st.instance_registry());
    if (type && type->kind == NodeKind::ReferenceType) type = child_at(*type, 0);
    type = ast_helpers::peel_cv(type);
    if (access.punct_id == PunctuatorId::Arrow && type
        && type->kind == NodeKind::PointerType) type = child_at(*type, 0);
    const Declaration* receiver = type
        ? class_decl_for_type(*type, st, from, st.instance_registry()) : nullptr;
    // A protected static can be accessed by a friend of a derived class,
    // even through a base object; that class need not appear in this scope.
    if (member.is_static_member && member.access == Declaration::Access::Protected)
        return false;
    return receiver && member_provably_inaccessible(*receiver, *receiver, member, from);
}

// The class nearest to `cls`, that class or a base of it, whose using-declaration names a member `name` of `owner`,
// and the access that it gives.
static std::pair<const Declaration*, Declaration::Access> named_by_using(const Declaration& cls, const Declaration* owner,
                                                                         std::string_view name, int depth = 0) {
    std::pair<const Declaration*, Declaration::Access> out{nullptr, Declaration::Access::Unspecified};
    if (&cls == owner || !cls.ast_node || depth > 16) return out;
    const auto here = using_declaration_access(*cls.ast_node, name);
    if (here != Declaration::Access::Unspecified) return {&cls, here};
    for (const Declaration* const base : cls.bases) {
        const auto found = base ? named_by_using(*base, owner, name, depth + 1) : out;
        if (found.first && (!out.first || found.second == Declaration::Access::Public)) out = found;
    }
    return out;
}

bool imports_an_unread_conversion_function(const Declaration& cls, int depth) {
    if (!cls.ast_node || depth > 16) return true;
    const Scope* scope = cls.introduced_scope;
    if (scope && scope->kind == ScopeKind::TemplateParams)
        for (const Scope* const inner : scope->children)
            if (inner && inner->kind == ScopeKind::Class) { scope = inner; break; }
    for (const NodePtr& c : cls.ast_node->children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const NodePtr& m : c->children) {
            const Node* const name = m && m->kind == NodeKind::UsingDecl ? child_at(*m, 0) : nullptr;
            const Node* const leaf = name && !name->children.empty() ? name->children.back().get() : nullptr;
            if (leaf && leaf->kind == NodeKind::OperatorName && !leaf->children.empty()
                && !(scope && scope->by_name.count(canonical::operator_function_name(*leaf)))) return true;
        }
    }
    return std::any_of(cls.bases.begin(), cls.bases.end(),
                       [&](const Declaration* b) { return !b || imports_an_unread_conversion_function(*b, depth + 1); });
}

bool using_declaration_makes_public(const Declaration& cls, const Declaration& member) {
    return member.owning_scope && named_by_using(cls, member.owning_scope->owning_decl, member.name).second
        == Declaration::Access::Public;
}

bool member_provably_inaccessible(const Declaration& naming, const Declaration& holder,
                                  const Declaration& member, const Scope* from,
                                  bool through_object) {
    if (!from || !member.owning_scope) return false;
    // An instance of a member template has the access of the template.
    Declaration::Access level = member.access == Declaration::Access::Unspecified && member.specialization_of
        ? member.specialization_of->access : member.access;
    const Declaration* const owner = member.owning_scope->owning_decl;
    // ... and its name, which `using B::operator+;` says.
    const auto [importer, imported] =
        named_by_using(holder, owner, member.specialization_of ? member.specialization_of->name : member.name);
    if (importer) level = imported;
    // A class derived from it has no more right to a private member than any other code.
    if (level == Declaration::Access::Private)
        return outside_class(holder, from) && (!owner || outside_class(*owner, from))
            && (!importer || importer == &holder || outside_class(*importer, from));
    const bool strict = through_object && !member.is_static_member
        && (member.kind == DeclKind::Function || member.kind == DeclKind::Variable);
    return level == Declaration::Access::Protected && unprivileged_context(&naming, from, 0, strict);
}

bool context_is_unprivileged(const Declaration& cls, const Scope* from) {
    return from && unprivileged_context(&cls, from);
}

namespace {
// [class.protected]/1 for a CONSTRUCTOR: the object it creates is a
// `cls`, never an object of a class derived from the context, so a
// derived class's member gains nothing over any other function — a
// protected constructor is reachable only from `cls`'s own members (and
// the classes nested in it), from its friends, and as a base-subobject
// mem-initializer, which never asks this question. So the context is
// unprivileged unless a class scope on its chain (or on a closure's
// `lambda_enclosing` edge) is `cls` itself. One-sided like
// `unprivileged_context`: a class with any friend is not judged, and a
// class scope whose owner is unknown or spelled like `cls` (a template
// instance next to its primary) counts as `cls`.
bool ctor_context_unprivileged(const Declaration* cls, const Scope* from,
                               int depth = 0) {
    if (!cls || !cls->ast_node || depth > 16
        || may_be_a_friend(*cls->ast_node, from)) return false;
    for (const Scope* s = from; s; s = s->parent) {
        if (s->kind == ScopeKind::Class
            && (!s->owning_decl || s->owning_decl == cls
                || s->owning_decl->name == cls->name)) return false;
        // A closure of which the place is not known is not judged.
        if (s->kind == ScopeKind::Class && !written_in(*s)
            && s->owning_decl->ast_node
            && s->owning_decl->ast_node->lambda_pointer_conversion
                   != LambdaPointerConversion::NotClosure) return false;
        if (written_in(*s)
            && !ctor_context_unprivileged(cls, written_in(*s), depth + 1))
            return false;
    }
    return true;
}

bool declares_constructor(const Declaration& member) {
    const Node* n = member.ast_node;
    if (n && n->kind == NodeKind::TemplateDecl) n = template_wrapped_decl(*n);
    return n && (n->kind == NodeKind::CtorDef || n->kind == NodeKind::CtorDecl);
}
}  // namespace

bool destructor_provably_inaccessible(const Declaration& cls, KeywordId access, const Scope* from) {
    return from && (access == KeywordId::Private || access == KeywordId::Protected)
        && ctor_context_unprivileged(&cls, from);
}

bool selected_conversion_provably_inaccessible(const Declaration& member, const Scope* from, const Declaration* object) {
    if (object && using_declaration_makes_public(*object, member)) return false;
    const Scope* owner = member.owning_scope;
    while (owner && owner->kind == ScopeKind::TemplateParams) owner = owner->parent;
    if (!owner || owner->kind != ScopeKind::Class) return false;
    if (declares_constructor(member)) {
        if (!ctor_context_unprivileged(owner->owning_decl, from)) return false;
    } else if (!unprivileged_context(owner->owning_decl, from)) {
        return false;
    }
    // Inherited constructors retain the access of the base constructor,
    // independent of the access of the using-declaration.
    return member.access == Declaration::Access::Private || member.access == Declaration::Access::Protected;
}
