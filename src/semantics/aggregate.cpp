#include "semantics/aggregate.h"

#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"

#include <unordered_set>

namespace semantics {

std::vector<const Declaration*> own_data_members(
    const Declaration* cls) {
    std::vector<const Declaration*> out;
    if (!cls || cls->kind != DeclKind::Type) return out;
    if (!cls->ast_node) return out;
    if (cls->ast_node->kind != NodeKind::ClassDecl) return out;
    // Locate the ClassBody — usually the last child, but a
    // `BaseSpec` may sit between the name and the body.
    const Node* body = nullptr;
    for (const auto& c : cls->ast_node->children) {
        if (c && c->kind == NodeKind::ClassBody) {
            body = c.get();
            break;
        }
    }
    if (!body || !cls->introduced_scope) return out;
    for (const auto& m : body->children) {
        if (!m) continue;
        const Node* member = m.get();
        if (member->kind == NodeKind::DeclModifierList
            && !member->children.empty()) {
            member = member->children.back().get();
        }
        if (!member) continue;
        if (member->kind != NodeKind::VarDecl
            && member->kind != NodeKind::BitFieldDecl
            && member->kind != NodeKind::FieldDecl) continue;
        // Field name is at `children[1]` (Type / Name / [Init]).
        if (member->children.size() < 2 || !member->children[1]) continue;
        const Node& name_n = *member->children[1];
        if (name_n.kind != NodeKind::NameRef) continue;
        const auto* hit = cls->introduced_scope->find_direct(name_n.text);
        if (!hit) continue;
        for (const Declaration* d : *hit) {
            if (d && d->kind == DeclKind::Variable
                && d->ast_node == member) {
                if (!d->is_static_member) out.push_back(d);
                break;
            }
        }
    }
    return out;
}

const Node* peel_member(const Node* member) {
    if (member && member->kind == NodeKind::DeclModifierList
        && !member->children.empty()) {
        return member->children.back().get();
    }
    return member;
}

bool is_ctor_node(const Node& n) {
    return n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl;
}

bool template_wraps_ctor(const Node& template_decl) {
    const Node* inner = template_wrapped_decl(template_decl);
    if (!inner) return false;
    if (inner->kind == NodeKind::TemplateDecl) return template_wraps_ctor(*inner);
    inner = peel_member(inner);
    return inner && is_ctor_node(*inner);
}

bool inherits_constructors(const Declaration& cls, const Node& using_decl) {
    if (ast_helpers::using_names_constructors(using_decl)) return true;
    if (using_decl.kind != NodeKind::UsingDecl || using_decl.keyword_id == KeywordId::Enum
        || using_decl.children.empty() || !using_decl.children[0])
        return false;
    const Node& path = *using_decl.children[0];
    if (path.kind != NodeKind::QualifiedName || path.children.size() < 2) return false;
    const Node* last = path.children.back().get();
    const Node* qualifier = path.children[path.children.size() - 2].get();
    if (!last || last->kind != NodeKind::NameRef || !qualifier
        || qualifier->kind != NodeKind::NameRef)
        return false;
    bool names_base = false;
    for (const Declaration* base : cls.bases) {
        if (!base) continue;
        std::string_view leaf = base->name;   // `n::A<int>`
        leaf = leaf.substr(0, leaf.find('<'));
        if (const std::size_t colons = leaf.rfind("::"); colons != std::string_view::npos)
            leaf.remove_prefix(colons + 2);
        // `using A::B;` with the bases A and B names the type B of A.
        if (leaf == qualifier->text) return false;
        if (leaf == last->text) names_base = true;
    }
    return names_base;
}

const Node* class_body_of(const Declaration* d) {
    if (!d || d->kind != DeclKind::Type || !d->ast_node) return nullptr;
    if (d->ast_node->kind != NodeKind::ClassDecl) return nullptr;
    for (const auto& c : d->ast_node->children) {
        if (c && c->kind == NodeKind::ClassBody) return c.get();
    }
    return nullptr;
}

bool has_virtual_member(const Node& class_body) {
    for (const auto& c : class_body.children) {
        if (!c) continue;
        if (c->kind != NodeKind::DeclModifierList) continue;
        for (const auto& m : c->children) {
            if (m && m->kind == NodeKind::TokenKw
                && m->keyword_id == KeywordId::Virtual) {
                return true;
            }
        }
    }
    return false;
}

namespace {
// #1625 — the base graph can hold a CYCLE: scope_builder's CB-211
// approximation answers a template-id base with the PRIMARY template's
// Declaration, so mutually recursive templates (`template<int N> struct
// A : B<N - 1> {}; template<int N> struct B : A<N - 1> {};`) link the
// two primaries both ways. `seen` makes the walk terminate; the answer
// is an "any", so visiting a class once is exact.
bool any_in_hierarchy_seen(const Declaration* d, bool (*pred)(const Node&),
                           std::unordered_set<const Declaration*>& seen) {
    if (!d || !seen.insert(d).second) return false;
    if (const Node* body = class_body_of(d)) {
        if (pred(*body)) return true;
    }
    for (const Declaration* base : d->bases) {
        if (any_in_hierarchy_seen(base, pred, seen)) return true;
    }
    return false;
}
}  // namespace

bool any_in_hierarchy(const Declaration* d, bool (*pred)(const Node&)) {
    std::unordered_set<const Declaration*> seen;
    return any_in_hierarchy_seen(d, pred, seen);
}

KeywordId default_member_access(const Node& class_body) {
    return class_body.keyword_id == KeywordId::Class ? KeywordId::Private
                                                      : KeywordId::Public;
}

namespace {

// True when the class body declares no constructor at all. Since C++20
// ([dcl.init.aggr], P1008R1) an aggregate must have no *user-declared*
// constructors, so unlike triviality, an `= default` ctor still
// disqualifies.
//
// A DESTRUCTOR is deliberately not tested. [dcl.init.aggr]/1 lists
// what disqualifies an aggregate — user-declared/inherited
// constructors, private or protected direct non-static data members,
// virtual functions, and virtual/private/protected base classes — and
// a destructor is on none of those lists. This helper used to reject
// one and answered `false` for the well-formed
// `struct D { ~D(){} int a; };` (#911).
//
// #2768 — a constructor TEMPLATE is a user-declared constructor too
// (`template<class U> S(U);`), and it sits in the body wrapped in a
// TemplateDecl, which `peel_member` does not open. Missing it stamped
// such a class `Aggregate`, so `return {41};` — whose lowering asks
// this verdict before running constructor selection — wrote the list
// into the fields member-wise and the constructor never ran. The
// `__is_aggregate` facts walk (intrinsics.cpp `collect_decl_facts`)
// always opened the wrapper; this is the same reading.
bool has_no_declared_ctor(const Declaration& d, const Node& class_body) {
    for (const auto& c : class_body.children) {
        const Node* probe = peel_member(c.get());
        // `using Ts::Ts...;` of a pattern.
        if (probe && probe->kind == NodeKind::PackExpansion && !probe->children.empty())
            probe = probe->children[0].get();
        if (!probe) continue;
        if (probe->kind == NodeKind::TemplateDecl) {
            if (template_wraps_ctor(*probe)) return false;
            continue;
        }
        if (is_ctor_node(*probe)) return false;
        // An inherited constructor counts as well ([dcl.init.aggr]/1.1).
        if (inherits_constructors(d, *probe)) return false;
    }
    return true;
}

// [dcl.init.aggr]/1 — an aggregate has no private or protected DIRECT
// non-static DATA members. Three exclusions matter and are each
// verified against clang: a member FUNCTION may be private, a STATIC
// data member may be private, and a base's private members do not
// disqualify the derived class (the rule says "direct").
bool has_nonpublic_data_member(const Node& class_body) {
    KeywordId access = default_member_access(class_body);
    for (const auto& c : class_body.children) {
        if (!c) continue;
        if (c->kind == NodeKind::AccessSpec) {
            access = c->keyword_id;
            continue;
        }
        // The one non-static-data-member predicate (#785): it peels the
        // DeclModifierList a `mutable` / `alignas` member rides in and
        // refuses a static one. A bit-field counts like any other
        // member — `class A { int a : 3; public: int b; };` is not an
        // aggregate (#911). An unnamed one is no member; an anonymous union is.
        const Node* const m = ast_helpers::nonstatic_data_member(c.get());
        if (m ? ast_helpers::is_unnamed_bit_field(*m) : !ast_helpers::is_anonymous_member(*c)) continue;
        if (access != KeywordId::Public) return true;
    }
    return false;
}

// [dcl.init.aggr]/1 — an aggregate has no virtual, private or
// protected base classes. DIRECT bases only: `struct A : public M`
// stays an aggregate even when `M` itself has a private base, a
// private data member or a user-declared constructor (all three
// checked against clang). The one property that DOES propagate is a
// virtual function, and `any_in_hierarchy` carries that leg.
//
// A base's access defaults to the DERIVING class's introducing
// keyword, so `class A : B` has a private base while `struct A : B`
// has a public one. `BaseSpec` keeps the access in `keyword_id`
// (Invalid when unspelled) and marks a virtual base with
// `int_value == 1`; the node is a direct child of `ClassDecl` for a
// single base and wrapped in a `BaseSpecList` for several.
bool has_nonaggregate_base(const Declaration* d) {
    if (!d || d->kind != DeclKind::Type || !d->ast_node) return false;
    const Node& decl = *d->ast_node;
    if (decl.kind != NodeKind::ClassDecl) return false;
    const KeywordId dflt = decl.keyword_id == KeywordId::Class
                               ? KeywordId::Private
                               : KeywordId::Public;
    auto bad = [&](const Node& bs) {
        if (bs.int_value == 1) return true;               // virtual base
        const KeywordId acc =
            bs.keyword_id == KeywordId::Invalid ? dflt : bs.keyword_id;
        return acc != KeywordId::Public;
    };
    for (const auto& c : decl.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) {
            if (bad(*c)) return true;
        } else if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) {
                if (b && b->kind == NodeKind::BaseSpec && bad(*b)) return true;
            }
        }
    }
    return false;
}

}  // namespace

const char* aggregate_verdict_name(AggregateVerdict v) {
    switch (v) {
        case AggregateVerdict::NotAClass:          return "not-a-class";
        case AggregateVerdict::Aggregate:          return "aggregate";
        case AggregateVerdict::DeclaredCtor:       return "declared-ctor";
        case AggregateVerdict::NonPublicData:      return "nonpublic-data";
        case AggregateVerdict::BadBase:            return "bad-base";
        case AggregateVerdict::VirtualFn:          return "virtual-fn";
        case AggregateVerdict::InheritedVirtualFn: return "inherited-virtual-fn";
    }
    return "?";
}

AggregateVerdict classify_aggregate(const Declaration* d) {
    if (!d || d->kind != DeclKind::Type || !d->ast_node
        || d->ast_node->kind != NodeKind::ClassDecl) {
        return AggregateVerdict::NotAClass;
    }
    const Node* body = class_body_of(d);
    // Forward declaration only: answer Aggregate, matching what the
    // trait arm always answered; an incomplete type cannot be
    // brace-initialised downstream anyway.
    if (!body) return AggregateVerdict::Aggregate;
    if (!has_no_declared_ctor(*d, *body)) return AggregateVerdict::DeclaredCtor;
    if (has_nonpublic_data_member(*body)) {
        return AggregateVerdict::NonPublicData;
    }
    if (has_nonaggregate_base(d)) return AggregateVerdict::BadBase;
    if (has_virtual_member(*body)) return AggregateVerdict::VirtualFn;
    if (any_in_hierarchy(d, has_virtual_member)) {
        return AggregateVerdict::InheritedVirtualFn;
    }
    return AggregateVerdict::Aggregate;
}

}  // namespace semantics
