#pragma once

#include "parser/ast.h"

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>

// Small, shape-only AST accessors that several semantics passes had each
// re-typed by hand (#1052, docs/design/consolidation/dups.md). Nothing
// here looks anything up or mutates: they are pure walks over
// `Node::kind` / `Node::children`, safe to call from any phase that
// holds a `const Node*`.
//
// They live in their own namespace on purpose. The copies these replace
// sit in anonymous namespaces inside individual .cpp files; a global
// `child_at` would be found by ADL on `Node` alongside such a copy and
// make the unqualified call ambiguous, so callers say
// `using ast_helpers::peel_cv;` (or qualify) and any not-yet-migrated
// local copy keeps winning unqualified lookup in its own file.
namespace ast_helpers {

// [class.static.data]/4 — an out-of-line DEFINITION of a static data
// member and its in-class declaration are one entity, and the one node
// its Declaration keeps must be the one carrying the initializer: the
// definition's (`int S::n = next();`, `int S::a[3] = {…};`), unless the
// definition has none and the in-class declaration does (`static const
// int k = 4;` + `const int S::k;`, which adds storage only). Shared by
// scope_builder's `register_var_decl` and the lowerer's explicit-
// specialisation route (`collect_globals_inner`).
inline bool static_member_def_supersedes(const Node* in_class,
                                         const Node& def) {
    const bool def_has_init = def.children.size() >= 3 && def.children[2];
    const bool prev_has_init =
        in_class && in_class->kind == NodeKind::VarDecl
        && in_class->children.size() >= 3 && in_class->children[2];
    return def_has_init || !prev_has_init;
}

// Child `i`, or null when the node does not have that many. The bounds
// check is the point: several node kinds are built with fewer children
// than their canonical shape while the parser fixpoint is still running.
inline const Node* child_at(const Node& n, std::size_t i) {
    return i < n.children.size() ? n.children[i].get() : nullptr;
}

// What a function type spells in the node's flags, `noexcept` and `volatile`: a
// structural key of a type holds it beside `keyword_id` and `punct_id`, or
// `R(A)` and `R(A) noexcept` ([dcl.fct]/8, [except.spec]/7) are one key.
inline void append_function_type_flags(const Node& n, std::string& out) {
    if (n.is_noexcept) out += 'n';
    if (n.is_volatile_method) out += 'v';
}

// The parser can put the explicit argument list around a qualified name
// (B<T>::f<U>) or around its final component. Both name the same member.
struct MemberFunctionName {
    const Node* leaf = nullptr;
    const Node* template_id = nullptr;
    const Node* qualified = nullptr;
};
inline MemberFunctionName member_function_name(const Node& n) {
    MemberFunctionName out;
    out.leaf = &n;
    for (int hop = 0; hop < 3; ++hop) {
        const Node* cur = out.leaf;
        if (cur->kind == NodeKind::TemplateId && !out.template_id
            && !cur->children.empty() && cur->children[0]) {
            out.template_id = cur;
            out.leaf = cur->children[0].get();
        } else if (cur->kind == NodeKind::QualifiedName && !out.qualified
                   && cur->children.size() >= 2 && cur->children.back()) {
            out.qualified = cur;
            out.leaf = cur->children.back().get();
        } else {
            break;
        }
    }
    return out;
}

inline NodePtr member_function_qualifier(const MemberFunctionName& name) {
    if (!name.qualified) return nullptr;
    NodePtr prefix = deep_copy(*name.qualified);
    prefix->children.pop_back();
    if (prefix->children.size() == 1) {
        NodePtr head = std::move(prefix->children[0]);
        head->is_global_qualified |= prefix->is_global_qualified;
        return head;
    }
    return prefix;
}

// `(O<long>::In)::x`, a qualified name whose qualifier is one, as `O<long>::In::x`.
inline void flatten_qualified_names(Node& n) {
    for (auto& c : n.children)
        if (c) flatten_qualified_names(*c);
    if (n.kind != NodeKind::QualifiedName || n.children.empty() || !n.children[0]
        || n.children[0]->kind != NodeKind::QualifiedName) return;
    n.is_global_qualified = n.is_global_qualified || n.children[0]->is_global_qualified;
    auto parts = std::move(n.children[0]->children);
    for (std::size_t i = 1; i < n.children.size(); ++i) parts.push_back(std::move(n.children[i]));
    n.children = std::move(parts);
}

// `n` holds a call that is evaluated.
inline bool holds_call(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::LambdaExpr) return false;
    if (n.kind == NodeKind::CallExpr) return true;
    for (const auto& c : n.children)
        if (c && holds_call(*c)) return true;
    return false;
}

// The type an alias declaration names: `children[0]` for
// `typedef T N;` (the name is children[1]), `children[1]` for
// `using N = T;` (the name is children[0]). Null for anything else or
// for a malformed node. Hoisted out of scope_builder.cpp in C-5 (D7)
// so the ONE alias-equivalence predicate can be shared with
// merge_program's cross-TU dedup.
inline const Node* alias_target_of(const Node& n) {
    if (n.kind == NodeKind::TypedefDecl) {
        return n.children.empty() ? nullptr : n.children[0].get();
    }
    if (n.kind == NodeKind::UsingAliasDecl) {
        return n.children.size() >= 2 ? n.children[1].get() : nullptr;
    }
    return nullptr;
}

// The name an alias declaration introduces, or null.
inline const Node* alias_name_of(const Node& n) {
    if (n.kind == NodeKind::TypedefDecl) {
        return n.children.size() >= 2 ? n.children[1].get() : nullptr;
    }
    if (n.kind == NodeKind::UsingAliasDecl) {
        return n.children.empty() ? nullptr : n.children[0].get();
    }
    return nullptr;
}

// Strip every `QualifiedType` (cv) wrapper off a type node. A childless
// `QualifiedType` yields null rather than indexing out of bounds — the
// guard is `child_at`'s and must stay mediated by it.
inline const Node* peel_cv(const Node* type) {
    while (type && type->kind == NodeKind::QualifiedType) {
        type = child_at(*type, 0);
    }
    return type;
}

// #2879 — the cv-qualifiers of a declared type that decide the
// [basic.link]/3.2 const rule below, as `kLinkageCvConst |
// kLinkageCvVolatile` bits: every `QualifiedType` wrapper, through an
// array to its element (an array's cv-qualification is its element's,
// [basic.type.qualifier]/3). A cv-qualifier that arrives through a
// typedef-name or an alias (`typedef const int CI; CI k;` — the
// typedef's cv-qualifiers are the declared type's, [dcl.type.cv]/1) is
// not in the shape: a caller that can tell which alias a bare type NAME
// denotes passes `alias_cv`, answering that alias's bits (0 for a name
// that is no alias it knows — the shape's own answer).
inline constexpr unsigned kLinkageCvConst = 1;
inline constexpr unsigned kLinkageCvVolatile = 2;
using AliasCvFn = std::function<unsigned(const Node& name)>;
inline unsigned linkage_cv_bits(const Node* t, const AliasCvFn* alias_cv) {
    unsigned bits = 0;
    while (t) {
        if (t->kind == NodeKind::QualifiedType) {
            if (t->keyword_id == KeywordId::Volatile) bits |= kLinkageCvVolatile;
            if (t->keyword_id == KeywordId::Const) bits |= kLinkageCvConst;
            t = child_at(*t, 0);
            continue;
        }
        if (t->kind == NodeKind::ArrayType) {
            t = child_at(*t, 0);
            continue;
        }
        if (t->kind == NodeKind::NameRef && alias_cv && *alias_cv) {
            bits |= (*alias_cv)(*t);
        }
        break;
    }
    return bits;
}

// [basic.link]/3.2 — does a NAMESPACE-scope, non-template variable
// declaration `var_decl` (VarDecl: Type, declarator, [init]) have
// INTERNAL linkage because of its const-ness? It does when its type is
// const-qualified and not volatile — `const int K`, `int* const P`, an
// array of const (`const int A[2]`, [basic.type.qualifier]/3) — or it
// is `constexpr` (which makes the object const, [dcl.constexpr]/10),
// unless it is `extern` or `inline`. `const char* S` is a pointer TO
// const: external. The caller owns the rest of the rule — a template is
// excluded, `static` is internal on its own, and a variable PREVIOUSLY
// declared with external linkage (`extern const int K;` then `const int
// K = 3;`) stays external, which only scope building can see. A
// `const` that arrives through a typedef (`typedef const int CI; CI k;`)
// is not visible to a shape test: the caller's `alias_cv` answers it
// (`linkage_cv_bits`, #2879); without one it reads external.
inline bool const_gives_internal_linkage(const Node& var_decl,
                                         bool is_constexpr, bool is_extern,
                                         bool is_inline,
                                         const AliasCvFn* alias_cv = nullptr) {
    if (var_decl.kind != NodeKind::VarDecl || is_extern || is_inline) {
        return false;
    }
    // `const int S::k = 4;` defines a static data MEMBER (and `const
    // int ns::k = 4;` a variable an earlier declaration introduced):
    // its linkage is the member's / that declaration's, never this rule's.
    const Node* declarator = child_at(var_decl, 1);
    if (declarator && declarator->kind == NodeKind::QualifiedName) {
        return false;
    }
    if (is_constexpr) return true;
    const unsigned bits = linkage_cv_bits(child_at(var_decl, 0), alias_cv);
    return (bits & kLinkageCvConst) && !(bits & kLinkageCvVolatile);
}

// Strip every enclosing `(...)` off an expression. A `ParenExpr` with no
// (or a null) child stops the walk and is returned as-is — callers rely
// on getting back a non-null node whenever they passed one in.
inline const Node* peel_parens(const Node* e) {
    while (e && e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    return e;
}

// The integer literal `0`, `(0)`, `0L`: the one null pointer constant that has
// no type of its own ([conv.ptr]/1).
inline bool is_zero_literal(const Node& arg) {
    const Node* n = peel_parens(&arg);
    return n && n->kind == NodeKind::IntegerLit && n->int_value == 0
        && !n->replaces_template_param;
}

// Child `i` of `n` is, or initialises, what must be a constant: a template
// argument, the condition of a static_assert or of an `if constexpr`, an array
// bound, a case label, a constexpr variable.
inline bool requires_constant(const Node& n, std::size_t i) {
    switch (n.kind) {
        case NodeKind::TemplateArgList: return true;
        case NodeKind::ArrayType: return i == 1;
        case NodeKind::StaticAssertDecl: return i == 0;
        case NodeKind::CaseLabel: return true;
        case NodeKind::IfStmt: return i == 0 && n.keyword_id == KeywordId::Constexpr;
        case NodeKind::DeclModifierList:
            if (i + 1 != n.children.size() || !n.children[i] || n.children[i]->kind != NodeKind::VarDecl)
                return false;
            for (const auto& c : n.children)
                if (c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Constexpr) return true;
            return false;
        default: return false;
    }
}

// Is `n` the bare `auto` builtin type node? (`decltype(auto)` and a
// constrained `Concept auto` are OTHER node kinds and answer false here;
// the callers that care compose those tests themselves.)
inline bool is_auto_builtin(const Node& n) {
    return n.kind == NodeKind::BuiltinType
        && n.keyword_id == KeywordId::Auto;
}

// Is `n` the `decltype(auto)` placeholder — a `DecltypeExpr` whose one
// child is the bare `auto` builtin? (#1052 D1: hoisted out of
// resolve_auto.cpp when `bind_capture_types` needed the same test to
// recognise the anchor a `decltype(auto)` local leaves in a closure
// capture field — #1283 C2 gap 4g.)
inline bool is_decltype_auto(const Node& n) {
    return n.kind == NodeKind::DecltypeExpr
        && n.children.size() == 1
        && n.children[0]
        && is_auto_builtin(*n.children[0]);
}

// Is the return type `t` of a function left to its definition: `auto`, `const auto&`, `decltype(auto)`
// ([dcl.spec.auto.general]/3)?
inline bool is_deduced_return_type(const Node& t) {
    const Node* n = &t;
    while ((n->kind == NodeKind::ReferenceType || n->kind == NodeKind::QualifiedType) && !n->children.empty() && n->children[0])
        n = n->children[0].get();
    return is_auto_builtin(*n) || is_decltype_auto(*n);
}

// Is `name` compiler-synthesised? Everything the pipeline invents for
// itself is spelled with a leading `__`, and the validators use that to
// stay silent on trees the user never wrote.
inline bool is_synthesised_name(std::string_view name) {
    return name.size() >= 2 && name[0] == '_' && name[1] == '_';
}

// Does the using-declaration name constructors ([class.qual]/2.2)? Decided
// by the parser on the names as written (`using A::A;`): in an instance the
// qualifier may be another one (`using B<int>::A;` for a base `A` that is a
// template parameter).
inline bool using_names_constructors(const Node& n) {
    return n.kind == NodeKind::UsingDecl && n.keyword_id != KeywordId::Enum
        && n.int_value == 1;
}

// THE answer to "is this ClassBody child a NON-STATIC DATA MEMBER, and
// which node declares it" (#785, #1052 one predicate per question). A
// data member with a leading specifier is wrapped: `mutable int m;` is
// `(DeclModifierList (TokenKw mutable) (VarDecl …))`, `alignas(8) int
// a;` is `(DeclModifierList (TokenKw alignas) (paren) (VarDecl …))`,
// and `static int s;` is the same wrapper with `static` — so a walk
// that tests the bare child for `VarDecl` silently drops every
// `mutable` / `alignas` member, and one that only peels counts the
// statics. This peels the wrapper (the declaration is its LAST child),
// refuses it when a keyword in it makes the member static (`static`,
// `thread_local`; `constexpr` / `inline` are valid on a data member
// only together with `static`), and returns the `VarDecl` /
// `BitFieldDecl` / `FieldDecl` — or null for anything else (methods,
// nested types, AccessSpecs, statics).
inline const Node* nonstatic_data_member(const Node* member) {
    if (!member) return nullptr;
    if (member->kind == NodeKind::DeclModifierList) {
        if (member->children.empty()) return nullptr;
        for (const auto& m : member->children) {
            if (m && m->kind == NodeKind::TokenKw
                && (m->keyword_id == KeywordId::Static
                    || m->keyword_id == KeywordId::ThreadLocal
                    || m->keyword_id == KeywordId::Constexpr
                    || m->keyword_id == KeywordId::Inline)) {
                return nullptr;
            }
        }
        member = member->children.back().get();
        if (!member) return nullptr;
    }
    if (member->kind == NodeKind::VarDecl
        || member->kind == NodeKind::BitFieldDecl
        || member->kind == NodeKind::FieldDecl) {
        return member;
    }
    return nullptr;
}

// An anonymous union or struct in a class body: its members are named as the
// enclosing class's ([class.union.anon]/1), and the parser gives one that
// declares a member its own name.
inline bool is_anonymous_member(const Node& m) {
    if (m.kind != NodeKind::ClassDecl) return false;
    bool body = false;
    for (const auto& c : m.children) {
        if (c && c->kind == NodeKind::NameRef) return false;
        body = body || (c && c->kind == NodeKind::ClassBody);
    }
    return body;
}

// `int : 3;`, which is no member of the class ([class.bit]/2).
inline bool is_unnamed_bit_field(const Node& m) {
    return m.kind == NodeKind::BitFieldDecl && m.children.size() == 2;
}

// A member that a structured binding names; an unnamed bit-field is none.
inline const Node* decomposed_member(const Node* member) {
    const Node* const m = nonstatic_data_member(member);
    return m && !is_unnamed_bit_field(*m) ? m : nullptr;
}

// A member declared under one of these names is static with or without the
// keyword ([class.free]/1).
inline bool names_allocation_function(const Node* name) {
    return name && name->kind == NodeKind::OperatorName
           && (name->keyword_id == KeywordId::New || name->keyword_id == KeywordId::Delete);
}

// The declared-type slot of the `index`-th field-like data member of a
// class definition, in declaration order, or null when `class_decl_ast`
// is not a `ClassDecl` / has no body / has fewer members. Field-like
// means `VarDecl` / `BitFieldDecl` / `FieldDecl` — methods, nested
// classes and AccessSpecs are skipped. #1231 hoisted it out of
// scope_builder.cpp so the ONE [dcl.struct.bind] member-wise walk can
// be shared by the scope builder's first attempt and resolve_auto's
// late retry.
inline const Node* field_decl_type_at(const Node& class_decl_ast,
                                      std::size_t index) {
    if (class_decl_ast.kind != NodeKind::ClassDecl) return nullptr;
    const Node* body = nullptr;
    for (const auto& c : class_decl_ast.children) {
        if (c && c->kind == NodeKind::ClassBody) { body = c.get(); break; }
    }
    if (!body) return nullptr;
    std::size_t cur = 0;
    for (const auto& m : body->children) {
        const Node* c = decomposed_member(m.get());
        if (!c) continue;
        if (c->children.empty()) continue;
        if (cur == index) return c->children[0].get();
        ++cur;
    }
    return nullptr;
}

// #2534 — the `index`-th field-like data member `field_decl_type_at`
// counts (its `VarDecl` / `BitFieldDecl` / `FieldDecl`, a
// `DeclModifierList` wrapper peeled), or null — the node a member's
// `Declaration::ast_node` points at.
inline const Node* field_decl_node_at(const Node& class_decl_ast,
                                       std::size_t index) {
    if (class_decl_ast.kind != NodeKind::ClassDecl) return nullptr;
    const Node* body = nullptr;
    for (const auto& c : class_decl_ast.children) {
        if (c && c->kind == NodeKind::ClassBody) { body = c.get(); break; }
    }
    if (!body) return nullptr;
    std::size_t cur = 0;
    for (const auto& m : body->children) {
        const Node* c = decomposed_member(m.get());
        if (!c) continue;
        if (c->children.empty()) continue;
        if (cur == index) return c;
        ++cur;
    }
    return nullptr;
}

// ---- Template parameters (#1476 review note 1 / #1052) -------------
//
// "Which child of a template parameter is its NAME, which its DEFAULT"
// is ONE rule, read here and nowhere else. The shapes the parser builds
// (template_decl.cpp's commit loop):
//
//   TemplateTypeParam      [NameRef name, default] | [NameRef name]
//                          | [default]              | []
//   TemplateNonTypeParam   [Type, NameRef name, default] | [Type, NameRef name]
//   TemplateTemplateParam  [TemplateParamList, NameRef name, default]
//                          | [TemplateParamList, NameRef name]
//                          | [TemplateParamList, default]
//                          | [TemplateParamList]
//
// An UNNAMED type / template-template parameter simply has no NameRef
// slot, so its default moves up one position: `class = void` is
// [BuiltinType void], not [NameRef, BuiltinType]. An unnamed NON-TYPE
// parameter never has that short shape — the parser gives it a
// `__nttpN` placeholder NameRef (so the placeholder is what
// `template_param_name` returns for it; its default is always child
// 2). Readers that indexed
// `children[1]` / `children[2]` by hand saw only the named shape.
//
// One exception to the short shape (#1568): an unnamed type /
// template-template parameter whose default is a bare NameRef (`class =
// D`, `template<class> class = Box`) would be spelled exactly like a
// named parameter with no default, so the parser gives it a `__tparamN`
// placeholder name, as it does an unnamed non-type parameter.

// The parameter's name node (a NameRef), or null when it is unnamed or
// not a template parameter at all.
inline const Node* template_param_name_node(const Node& p) {
    const Node* n = nullptr;
    if (p.kind == NodeKind::TemplateTypeParam) {
        n = child_at(p, 0);
    } else if (p.kind == NodeKind::TemplateNonTypeParam
               || p.kind == NodeKind::TemplateTemplateParam) {
        n = child_at(p, 1);
    } else {
        return nullptr;
    }
    return (n && n->kind == NodeKind::NameRef) ? n : nullptr;
}

// The parameter's name, or empty when it is unnamed.
inline std::string_view template_param_name(const Node& p) {
    const Node* n = template_param_name_node(p);
    return n ? std::string_view(n->text) : std::string_view();
}

// Adds the names of the parameters of `e`, a requires-expression or a lambda: they hide
// a member of the class around it, `requires(U make) { make(); }`.
inline void add_parameter_names(const Node& e, std::unordered_set<std::string_view>& names) {
    for (const auto& c : e.children) {
        if (!c) continue;
        if (c->kind == NodeKind::ParenGroup || c->kind == NodeKind::ParamList) add_parameter_names(*c, names);
        if (c->kind == NodeKind::ParamDecl && c->children.size() > 1 && c->children[1]
            && c->children[1]->kind == NodeKind::NameRef) names.insert(c->children[1]->text);
    }
}

// The parameter of the template `template_decl` that argument `k` stands for; a pack takes the rest.
inline const Node* template_param_for_argument(const Node* template_decl, std::size_t k) {
    const Node* const params = template_decl && template_decl->kind == NodeKind::TemplateDecl
        && !template_decl->children.empty() ? template_decl->children[0].get() : nullptr;
    if (!params || params->kind != NodeKind::TemplateParamList) return nullptr;
    for (std::size_t i = 0; i < params->children.size(); ++i) {
        const Node* const p = params->children[i].get();
        if (p && (i == k || (p->is_pack && i < k))) return p;
    }
    return nullptr;
}

// The parameter's default template argument, or null when it has none.
inline const Node* template_param_default(const Node& p) {
    // The non-type parameter always carries its name slot (a real name
    // or the parser's placeholder; scope_builder pads a null one), so
    // its default is always child 2.
    if (p.kind == NodeKind::TemplateNonTypeParam) return child_at(p, 2);
    std::size_t first = 0;  // index of the name-or-default slot
    if (p.kind == NodeKind::TemplateTypeParam) {
        first = 0;
    } else if (p.kind == NodeKind::TemplateTemplateParam) {
        first = 1;
    } else {
        return nullptr;
    }
    const std::size_t slot =
        template_param_name_node(p) ? first + 1 : first;
    return child_at(p, slot);
}

// ---- EnumDecl slots (the ONE reader of the enum-specifier's layout) ----
//
// rules/enum_decl.cpp builds `EnumDecl` children as
//   [NameRef name]? [enum-base type]? Enumerator…
// with `int_value` = 1 when the enum-base is present (ast.h). The
// NAME and the BASE cannot be told apart by node kind: `enum E {…}`
// and `enum : u64 {…}` both put one NameRef before the enumerators.
// Readers that skipped "every NameRef as the name" dropped an alias
// base (`enum A64 : u64` stored and promoted as `int`); readers that
// took "children[0] NameRef = the name" registered `enum : u64 {…}`
// as a type NAMED `u64`.
struct EnumDeclParts {
    const Node* name = nullptr;      // null for an unnamed enum
    const Node* base = nullptr;      // null when no enum-base is written
    std::size_t first_enumerator = 0;  // index of the first non-head child
};

inline EnumDeclParts enum_decl_parts(const Node& ed) {
    EnumDeclParts out;
    if (ed.kind != NodeKind::EnumDecl) return out;
    std::size_t heads = 0;
    while (heads < ed.children.size() && ed.children[heads]
           && ed.children[heads]->kind != NodeKind::Enumerator) {
        ++heads;
    }
    const bool has_base = ed.int_value != 0;
    std::size_t i = 0;
    if (heads > (has_base ? 1u : 0u)) out.name = ed.children[i++].get();
    if (has_base && i < heads) out.base = ed.children[i++].get();
    out.first_enumerator = heads;
    return out;
}

// [dcl.fct]/6 (C++23 P0847): a function whose first parameter is an
// explicit object parameter (`this S const& self`) — the parser stamps
// that ParamDecl's `keyword_id = This` (param_list.cpp). Such a member
// takes its object as an ordinary argument, so a predicate that ranks a
// member's arguments with the receiver stripped must not rank it.
inline bool has_explicit_object_parameter(const Node& fn) {
    for (const auto& c : fn.children) {
        if (!c || c->kind != NodeKind::ParamList) continue;
        for (const auto& p : c->children)
            if (p && p->kind == NodeKind::ParamDecl)
                return p->keyword_id == KeywordId::This;
        return false;
    }
    return false;
}

// A member function without a `this` though no `static` says so: an allocation function
// ([class.free]/1), or one with an explicit object parameter, whose object is an argument
// ([dcl.fct]/6; `explicit_object_call`, overload.h).
inline bool is_static_without_the_keyword(const Node& fn) {
    return (fn.children.size() > 1 && fn.children[1] && names_allocation_function(fn.children[1].get()))
        || has_explicit_object_parameter(fn);
}

// What the variable that the closure member `field` captures is declared as
// (`Node::captured_as`): `const int` for a `const int&` member of `[&k]`,
// `T&` for the `T` member of `[=]` over a reference. Null for any other node.
inline NodePtr captured_entity_type(const Node& field) {
    if (field.captured_as == Node::CapturedAs::None || field.captured_as == Node::CapturedAs::Own
        || field.children.empty() || !field.children[0]) return nullptr;
    const Node* held = field.children[0].get();
    if (held->kind == NodeKind::ReferenceType && !held->children.empty() && held->children[0])
        held = held->children[0].get();
    if (field.captured_const_added && held->kind == NodeKind::QualifiedType
        && held->keyword_id == KeywordId::Const && !held->children.empty() && held->children[0])
        held = held->children[0].get();
    NodePtr entity = deep_copy(*held);
    if (field.captured_as == Node::CapturedAs::Object) return entity;
    auto ref = std::make_unique<Node>();
    ref->kind = NodeKind::ReferenceType;
    ref->start_loc = held->start_loc;
    ref->end_loc = held->end_loc;
    ref->punct_id = field.captured_as == Node::CapturedAs::LvalueRef ? PunctuatorId::Amp
                                                                     : PunctuatorId::LogicalAnd;
    ref->children.push_back(std::move(entity));
    return ref;
}

// Calls `f` for each initializer of an init-capture of `lambda`, until one gives true. They are
// expressions of the function around the lambda ([expr.prim.lambda.capture]/6), unlike its body:
// `[v = co_await e]` suspends that function.
template <class LambdaNode, class F>
bool any_capture_initializer(LambdaNode& lambda, const F& f) {
    if (lambda.children.empty() || !lambda.children[0] || lambda.children[0]->kind != NodeKind::CaptureList)
        return false;
    for (auto& capture : lambda.children[0]->children) {
        if (!capture || capture->kind != NodeKind::Capture) continue;
        for (std::size_t i = 1; i < capture->children.size(); ++i)
            if (capture->children[i] && f(capture->children[i])) return true;
    }
    return false;
}

}  // namespace ast_helpers
