#include "semantics/merge_out_of_line_template_members.h"

#include "semantics/ast_helpers.h"

#include "parser/ast.h"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace semantics {
namespace {

// The declared name of a template parameter, whatever its flavour.
std::string_view template_param_name(const Node& p) {
    switch (p.kind) {
        case NodeKind::TemplateTypeParam:
            // `class T` / `typename T [= D]` — children[0] is the name.
            if (!p.children.empty() && p.children[0]
                && p.children[0]->kind == NodeKind::NameRef) {
                return p.children[0]->text;
            }
            return {};
        case NodeKind::TemplateNonTypeParam:
        case NodeKind::TemplateTemplateParam:
            // (Type|inner ParamList, NameRef [, default]).
            if (p.children.size() >= 2 && p.children[1]
                && p.children[1]->kind == NodeKind::NameRef) {
                return p.children[1]->text;
            }
            return {};
        default:
            return {};
    }
}

// Member template parameter names, in order, for renaming a definition
// into its declaration. Packs participate in renaming just like a
// scalar parameter; the class-owner matcher uses HeadParams instead.
std::vector<std::string_view> param_names(const Node& tpl) {
    std::vector<std::string_view> out;
    for (const auto& p : tpl.children) {
        if (!p) return {};
        const std::string_view n = template_param_name(*p);
        if (n.empty()) return {};
        out.push_back(n);
    }
    return out;
}

// A definition's body: a Block, or the TryStmt of a function-try-block.
bool is_function_body(const Node& n) {
    return n.kind == NodeKind::Block || n.kind == NodeKind::TryStmt;
}

// A child slot addressed as (list, index) rather than as a reference:
// replacing a node in a `ChildList` has to go through erase/insert so
// its per-kind shadow index stays in step with the new node's kind.
struct Slot {
    ChildList* list = nullptr;
    std::size_t idx = 0;
    Node* node() const { return (*list)[idx].get(); }
};

// A member function and a constructor hang the same information off
// different child slots: `FuncDecl`/`FuncDef` is
// (ReturnType, Name, ParamList, …) while `CtorDecl`/`CtorDef` has no
// return type and reads (Name, ParamList, [MemInitList], …). Every
// slot-indexing helper below goes through this so the two shapes share
// one code path (#509 for functions, #548 for constructors).
struct DefLayout {
    std::size_t name_idx = 1;
    std::size_t param_idx = 2;
};

bool def_layout(NodeKind k, DefLayout& out) {
    switch (k) {
        case NodeKind::FuncDecl:
        case NodeKind::FuncDef:
            out = DefLayout{1, 2};
            return true;
        case NodeKind::CtorDecl:
        case NodeKind::CtorDef:
            out = DefLayout{0, 1};
            return true;
        default:
            return false;
    }
}

// `constexpr` / `inline` / `consteval` on the definition wrap it in a
// DeclModifierList (#1933: every such definition was skipped, at
// namespace scope and under a template head alike). The in-class
// declaration carries the specifiers that matter ([dcl.constexpr]/1
// makes every declaration of a constexpr function say so), so the
// wrapper is dropped with the slot and only the definition moves.
NodePtr* definition_slot(NodePtr& src) {
    if (src->kind != NodeKind::DeclModifierList) return &src;
    NodePtr* slot = nullptr;
    for (auto& c : src->children) {
        if (!c) continue;
        if (c->kind == NodeKind::FuncDef || c->kind == NodeKind::CtorDef
            || c->kind == NodeKind::OutOfLineDtorDef
            || c->kind == NodeKind::VarDecl) {
            if (slot) return nullptr;
            slot = &c;
        } else if (c->kind != NodeKind::TokenKw) {
            return nullptr;
        }
    }
    return slot;
}

// A function or constructor definition with every part in its place. The
// optional mem-initializer list of a constructor moves the body slot.
bool defines_function(const Node& def) {
    if (def.kind != NodeKind::FuncDef && def.kind != NodeKind::CtorDef) return false;
    DefLayout lay;
    def_layout(def.kind, lay);
    if (def.children.size() < lay.param_idx + 2 || !def.children[lay.name_idx]) return false;
    const Node* body = def.kind == NodeKind::CtorDef
        ? def.children.back().get() : def.children[3].get();
    return body && is_function_body(*body);
}

// The name under which the specialisation of a member function hides the
// primary's definition (`spec_leaves`).
std::string specialized_function_leaf(const Node& def) {
    if (def.kind == NodeKind::OutOfLineDtorDef) return "~()";
    DefLayout lay;
    if (!def_layout(def.kind, lay) || def.children.size() <= lay.name_idx
        || !def.children[lay.name_idx]) return "()";
    const Node* name = def.children[lay.name_idx].get();
    if (name->kind == NodeKind::QualifiedName && !name->children.empty()
        && name->children.back()) name = name->children.back().get();
    return name->kind == NodeKind::NameRef ? std::string(name->text) + "()"
                                           : "operator()";
}

// Address the declaration in `list[i]`, looking through a
// `DeclModifierList` (`static`/`inline`/`explicit`/… prefix) to the
// declaration it wraps.
bool inner_decl_slot(ChildList& list, std::size_t i, Slot& out) {
    if (!list[i]) return false;
    if (list[i]->kind != NodeKind::DeclModifierList) {
        out = Slot{&list, i};
        return true;
    }
    ChildList& inner = list[i]->children;
    for (std::size_t k = 0; k < inner.size(); ++k) {
        DefLayout ignored;
        if (inner[k] && def_layout(inner[k]->kind, ignored)) {
            out = Slot{&inner, k};
            return true;
        }
    }
    return false;
}

const Node* param_list_of(const Node& fn) {
    DefLayout lay;
    if (!def_layout(fn.kind, lay)) return nullptr;
    if (fn.children.size() <= lay.param_idx) return nullptr;
    const Node* pl = fn.children[lay.param_idx].get();
    if (!pl || pl->kind != NodeKind::ParamList) return nullptr;
    return pl;
}

Node* param_list_of(Node& fn) {
    return const_cast<Node*>(param_list_of(static_cast<const Node&>(fn)));
}

std::size_t param_count(const Node& fn) {
    const Node* pl = param_list_of(fn);
    if (!pl) return 0;
    std::size_t n = 0;
    for (const auto& p : pl->children) {
        if (p && p->kind == NodeKind::ParamDecl) ++n;
    }
    return n;
}

// Rewrite every `NameRef` naming one of the definition's template
// parameters to the primary template's spelling for that parameter, so
// the class's substitution reaches it once the body sits inside the
// ClassBody. [temp.local]/6 forbids redeclaring a template-parameter
// name inside its own scope, so a bare name match cannot capture an
// unrelated entity. Applied as ONE pass over the subtree: a swap
// (`C<B, A>::f` against `template <class A, class B> struct C`) must not
// be applied twice.
void rename_template_params(
        Node& n, const std::vector<std::string_view>& from,
        const std::vector<std::string_view>& to) {
    if (n.kind == NodeKind::NameRef) {
        for (std::size_t i = 0; i < from.size(); ++i) {
            if (n.text == from[i]) {
                n.text = to[i];
                break;
            }
        }
    }
    for (auto& c : n.children) {
        if (c) rename_template_params(*c, from, to);
    }
}

// A structural spelling of a type subtree: `<payload>(children…)`. This
// runs in the dependent context, long before types resolve, so it can
// only compare what the source wrote — same spelling, same parameter.
// `from`/`to` rewrite the definition's template-parameter names into the
// primary template's spelling (the same mapping `rename_template_params`
// applies later), so `Box<U>::f(U)` still matches an in-class `f(T)`.
void spell_type(const Node& n, const std::vector<std::string_view>& from,
                const std::vector<std::string_view>& to, std::string& out) {
    // `text` alone does NOT identify a type leaf: `int` vs `double` is a
    // `BuiltinType` keyword_id, `unsigned` a type_modifiers bit, `const`
    // a `QualifiedType` keyword_id, `&`/`*` a punct_id. Spell every
    // payload field a type node can hang meaning on.
    out += std::to_string(static_cast<int>(n.kind));
    out += ':';
    out += std::to_string(static_cast<int>(n.keyword_id));
    out += ':';
    out += std::to_string(static_cast<int>(n.punct_id));
    out += ':';
    // #1872: a BuiltinType spells its IDENTITY bits, so an in-class
    // `f(T, int)` matches an out-of-line `f(T, signed)`; `signed char`
    // keeps its bit.
    out += std::to_string(static_cast<int>(
        n.kind == NodeKind::BuiltinType
            ? builtin_identity_modifiers(n.keyword_id, n.type_modifiers)
            : n.type_modifiers));
    out += ':';
    out += std::to_string(static_cast<long long>(n.int_value));
    out += ':';
    ast_helpers::append_function_type_flags(n, out);
    std::string_view text = n.text;
    if (n.kind == NodeKind::NameRef) {
        for (std::size_t i = 0; i < from.size() && i < to.size(); ++i) {
            if (text == from[i]) {
                text = to[i];
                break;
            }
        }
    }
    out += text;
    out += '(';
    for (const auto& c : n.children) {
        if (c) spell_type(*c, from, to, out);
        out += ',';
    }
    out += ')';
}

// The requires-clause of a declaration or of a template head, spelled as a
// type is; empty for none.
std::string spell_clause(const Node& decl,
                         const std::vector<std::string_view>& from,
                         const std::vector<std::string_view>& to) {
    std::string out;
    for (const auto& c : decl.children) {
        if (c && c->kind == NodeKind::RequiresClause) spell_type(*c, from, to, out);
    }
    return out;
}

// What a template head asks of its parameters: `template <Small U>` (the
// concept stands where a non-type parameter has its type) and
// `template <class U> requires Small<U>`.
std::string spell_head_constraints(const Node& tpl,
                                   const std::vector<std::string_view>& from,
                                   const std::vector<std::string_view>& to) {
    std::string out;
    for (const auto& p : tpl.children[0]->children) {
        if (p && p->kind == NodeKind::TemplateNonTypeParam && !p->children.empty()
            && p->children[0]) {
            spell_type(*p->children[0], from, to, out);
        }
        out += ';';
    }
    return out + spell_clause(tpl, from, to);
}

// The spelled parameter TYPES of `fn`, joined — parameter names and
// default arguments are deliberately excluded, they are not part of the
// signature.
std::string spell_params(const Node& fn,
                         const std::vector<std::string_view>& from,
                         const std::vector<std::string_view>& to) {
    std::string out;
    const Node* pl = param_list_of(fn);
    if (!pl) return out;
    for (const auto& p : pl->children) {
        if (!p || p->kind != NodeKind::ParamDecl) continue;
        if (p->is_pack) out += "...";
        if (!p->children.empty() && p->children[0]) {
            spell_type(*p->children[0], from, to, out);
        }
        out += ';';
    }
    return out;
}

// The same types under one spelling each, whatever alias the source wrote
// (`ParamTypeSpeller`); a top-level cv is no part of a signature
// ([dcl.fct]/5). False when one of them has no such spelling.
bool canonical_params(const Node& fn, const ParamTypeSpeller& speller,
                      std::string& out) {
    const Node* pl = param_list_of(fn);
    if (!pl) return true;
    for (const auto& p : pl->children) {
        if (!p || p->kind != NodeKind::ParamDecl) continue;
        if (p->is_pack || p->children.empty() || !p->children[0]) return false;
        const Node* type = ast_helpers::peel_cv(p->children[0].get());
        if (!type || !speller(*type, out)) return false;
        out += ';';
    }
    return true;
}

// A template head's parameters, in order: name, flavour, pack-ness.
// False when any parameter is unnamed (nothing can restate it).
struct HeadParams {
    const Node* tpl = nullptr;          // the TemplateDecl
    std::vector<std::string_view> names;
    std::vector<NodeKind> kinds;
    std::vector<bool> packs;
};

bool head_params(const Node& tpl, HeadParams& out) {
    if (tpl.children[0]->kind != NodeKind::TemplateParamList) return false;
    HeadParams hp;
    hp.tpl = &tpl;
    for (const auto& p : tpl.children[0]->children) {
        if (!p) return false;
        const std::string_view n = template_param_name(*p);
        if (n.empty()) return false;
        hp.names.push_back(n);
        hp.kinds.push_back(p->kind);
        hp.packs.push_back(p->is_pack);
    }
    out = std::move(hp);
    return true;
}

template <class Items, class Pred>
void keep_only(Items& items, Pred pred) {
    Items kept;
    for (auto& item : items) {
        if (pred(item)) kept.push_back(std::move(item));
    }
    items = std::move(kept);
}

// Two heads declare the same parameter shape position by position
// ([temp.spec.partial.member]/1: a member of a partial specialisation
// restates the partial specialisation's head).
bool same_head_shape(const HeadParams& a, const HeadParams& b) {
    return a.kinds == b.kinds && a.packs == b.packs;
}

// The owner of an out-of-line member definition, as found by
// `find_owner_body`: the ClassBody the member is declared in, and the
// rename map from the definition's template-parameter spelling to the
// spelling of the class head it restates (empty when nothing to rename).
struct Owner {
    Node* body = nullptr;
    std::string_view class_name;
    std::vector<std::string_view> from, to;
};

Node* class_body_of(Node& cd) {
    Node* body = nullptr;
    for (auto& c : cd.children) {
        if (c && c->kind == NodeKind::ClassBody) body = c.get();
    }
    return body;
}

// One plain-name step of the owner walk: every `namespace name { … }`
// body (a namespace can be reopened) or the ONE `struct name { … }`
// body in `cur`. A name that is both, or two class definitions of it,
// is not a step this syntactic walk can take.
bool step_plain_name(const std::vector<ChildList*>& cur, std::string_view name,
                     std::vector<ChildList*>& next, Node*& cls_body) {
    std::vector<ChildList*> ns;
    std::vector<Node*> cls;
    for (ChildList* list : cur) {
        for (auto& d : *list) {
            if (!d) continue;
            if (d->kind == NodeKind::NamespaceDecl) {
                if (d->children.size() < 2 || !d->children[0]
                    || !d->children[1]) continue;
                if (d->children[0]->kind != NodeKind::NameRef) continue;
                if (d->children[0]->text != name) continue;
                if (d->children[1]->kind != NodeKind::NamespaceBody) continue;
                ns.push_back(&d->children[1]->children);
            } else if (d->kind == NodeKind::ClassDecl) {
                if (d->children.empty() || !d->children[0]) continue;
                if (d->children[0]->kind != NodeKind::NameRef) continue;
                if (d->children[0]->text != name) continue;
                Node* body = class_body_of(*d);
                if (!body) continue;          // forward declaration
                cls.push_back(body);
            }
        }
    }
    if (!ns.empty() && !cls.empty()) return false;
    if (cls.size() > 1) return false;
    cls_body = cls.empty() ? nullptr : cls.front();
    if (cls_body) {
        next = {&cls_body->children};
    } else {
        next = std::move(ns);
    }
    return !next.empty();
}

// One template-id step `name<args>` of the owner walk, in `cur`: the
// class template this template-id names AS DEFINED — the primary when
// the arguments restate the definition's head in order (`C<T, Us...>`),
// the partial specialisation whose head has the definition's shape and
// whose arguments spell the same after renaming (`S<X*>` against
// `template <class Y> … S<Y*>::`), or, with no head left to consume,
// the explicit specialisation spelling the same arguments (`C<int>`).
// Exactly one hit, or no step.
//
// #3165 #1229 — with `prefix`, the candidates are instead the class
// templates and specialisations DEFINED through a qualified name that
// spells `prefix` and then `name` (`template <class U> struct ns::Q
// { … };`, `template <> struct ns::E<int*> { … };`), read from `cur` =
// the lists of a namespace the owner walk passed through, `prefix`
// being the components it walked from there.
struct ClassCandidate {
    Node* body;
    HeadParams head;
    bool same_constraints;              // as the definition's head has
};

struct QualComp;
bool reduce_qualified_class_head(const Node& h,
                                 const std::vector<QualComp>& prefix,
                                 std::string_view& leaf, const Node*& args);

bool step_template_id(const std::vector<ChildList*>& cur, std::string_view name,
                      const Node& args, const HeadParams* head, Owner& acc,
                      Node*& body_out,
                      const std::vector<QualComp>* prefix = nullptr) {
    if (args.kind != NodeKind::TemplateArgList) return false;
    bool restates = head && args.children.size() == head->names.size();
    if (restates) {
        for (std::size_t i = 0; i < args.children.size(); ++i) {
            const Node* a = args.children[i].get();
            if (a && head->packs[i] && a->kind == NodeKind::PackExpansion
                && a->children.size() == 1) {
                a = a->children[0].get();
            } else if (head->packs[i]) {
                a = nullptr;
            }
            if (!a || a->kind != NodeKind::NameRef
                || a->text != head->names[i]) {
                restates = false;
                break;
            }
        }
    }
    std::string want;
    spell_type(args, acc.from, acc.to, want);
    std::vector<ClassCandidate> found;
    for (ChildList* list : cur) {
        for (auto& d : *list) {
            if (!d || d->kind != NodeKind::TemplateDecl) continue;
            if (d->children.size() < 2 || !d->children[0] || !d->children.back()) {
                continue;
            }
            if (d->children[0]->kind != NodeKind::TemplateParamList) continue;
            Node& cd = *d->children.back();
            if (cd.kind != NodeKind::ClassDecl) continue;
            if (cd.children.empty() || !cd.children[0]) continue;
            const Node& h = *cd.children[0];
            const bool tpl_empty = d->children[0]->children.empty();
            HeadParams here;
            // The head as (leaf name, specialisation arguments or null).
            std::string_view hname;
            const Node* hargs = nullptr;
            if (prefix) {
                if (!reduce_qualified_class_head(h, *prefix, hname, hargs)) {
                    continue;
                }
            } else if (h.kind == NodeKind::NameRef) {
                hname = h.text;
            } else if (h.kind == NodeKind::TemplateId) {
                if (h.children.size() < 2 || !h.children[0] || !h.children[1]) {
                    continue;
                }
                if (h.children[0]->kind != NodeKind::NameRef) continue;
                hname = h.children[0]->text;
                hargs = h.children[1].get();
            } else {
                continue;
            }
            if (!hargs) {
                // The primary.
                if (!restates || hname != name) continue;
                if (!head_params(*d, here)) continue;
                if (!same_head_shape(here, *head)) continue;
            } else {
                if (hname != name) continue;
                if (head) {
                    // A partial specialisation restated by the head. Its
                    // arguments may LOOK like a restatement
                    // (`sel<H, T...>` against a primary `sel<Ts...>`);
                    // the shape check against the primary's own head
                    // above tells the two apart.
                    if (tpl_empty) continue;
                    if (!head_params(*d, here)) continue;
                    if (!same_head_shape(here, *head)) continue;
                    std::vector<std::string_view> from = acc.from, to = acc.to;
                    from.insert(from.end(), head->names.begin(),
                                head->names.end());
                    to.insert(to.end(), here.names.begin(), here.names.end());
                    std::string mine, theirs;
                    spell_type(args, from, to, mine);
                    spell_type(*hargs, {}, {}, theirs);
                    if (mine != theirs) continue;
                } else {
                    // An explicit specialisation.
                    if (!tpl_empty) continue;
                    std::string theirs;
                    spell_type(*hargs, {}, {}, theirs);
                    if (want != theirs) continue;
                }
            }
            Node* body = class_body_of(cd);
            if (!body) continue;              // forward declaration
            bool same_constraints = !head;
            if (head) {
                std::vector<std::string_view> from = acc.from, to = acc.to;
                from.insert(from.end(), head->names.begin(), head->names.end());
                to.insert(to.end(), here.names.begin(), here.names.end());
                same_constraints = spell_head_constraints(*head->tpl, from, to)
                                   == spell_head_constraints(*d, {}, {});
            }
            found.push_back({body, std::move(here), same_constraints});
        }
    }
    // Two partial specialisations may differ in their constraints alone
    // ([temp.spec.partial.general]/2).
    if (found.size() > 1) {
        keep_only(found, [](const ClassCandidate& c) { return c.same_constraints; });
    }
    if (found.size() != 1) return false;      // ambiguous — leave it alone
    if (head) {
        const HeadParams& here = found.front().head;
        acc.from.insert(acc.from.end(), head->names.begin(), head->names.end());
        acc.to.insert(acc.to.end(), here.names.begin(), here.names.end());
    }
    body_out = found.front().body;
    return true;
}

// Flatten an out-of-line qualifier into its components: `A<int>::N`
// arrives as QualifiedName(TemplateId, NameRef), `n::C<T>` as a
// TemplateId whose head is QualifiedName(n, C). Each component comes
// back as (name, template args or null). False on any other shape.
struct QualComp {
    std::string_view name;
    const Node* args = nullptr;
};

bool flatten_qualifier(const Node& q, std::vector<QualComp>& out) {
    switch (q.kind) {
        case NodeKind::NameRef:
            out.push_back({q.text, nullptr});
            return true;
        case NodeKind::QualifiedName:
            for (const auto& c : q.children) {
                if (!c || !flatten_qualifier(*c, out)) return false;
            }
            return !q.children.empty();
        case NodeKind::TemplateId: {
            if (q.children.size() < 2 || !q.children[0] || !q.children[1]) {
                return false;
            }
            if (!flatten_qualifier(*q.children[0], out)) return false;
            if (out.empty() || out.back().args) return false;
            out.back().args = q.children[1].get();
            return true;
        }
        default:
            return false;
    }
}

// #3165 #1229 — `h`, the head of a class template or specialisation
// written through a qualified name, reduced to its leaf name and its
// specialisation arguments (null for a primary) when its qualifier is
// exactly the plain names `prefix`.
bool reduce_qualified_class_head(const Node& h,
                                 const std::vector<QualComp>& prefix,
                                 std::string_view& leaf, const Node*& args) {
    if (h.kind != NodeKind::QualifiedName && h.kind != NodeKind::TemplateId) {
        return false;
    }
    std::vector<QualComp> comps;
    if (!flatten_qualifier(h, comps) || comps.size() != prefix.size() + 1) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (comps[i].args || prefix[i].args
            || comps[i].name != prefix[i].name) {
            return false;
        }
    }
    leaf = comps.back().name;
    args = comps.back().args;
    return true;
}

// THE owner walk of an out-of-line member definition (#1934 #1933 #2142
// #1874): the ClassBody its qualifier `comps` names, walked one
// component at a time from `scope` (every declaration list of the
// namespace the definition sits in — a namespace can be reopened) — namespaces, classes nested at any depth, and at most one
// template-id restating `head` (the definition's own template head; null
// for none / `template <>`), which names the primary or a partial
// specialisation; every other template-id names an explicit
// specialisation. `need_template` keeps a path of plain names out
// (lower_collect binds those, and a template head that no component
// consumed is not a class member definition this pass understands).
// `inner_head` (#2989) is a member CLASS template's head stacked under
// `head` (`template <class T> template <class U> int O<T>::I<U>::n`):
// once `head` is consumed, a later template-id restating `inner_head`
// names the member template's primary, and both must be consumed.
bool find_owner_body(const std::vector<ChildList*>& scope,
                     const std::vector<QualComp>& comps,
                     const HeadParams* head, bool need_template, Owner& out,
                     const HeadParams* inner_head = nullptr) {
    if (comps.empty() || scope.empty()) return false;
    Owner acc;
    std::vector<ChildList*> cur = scope;
    Node* body = nullptr;
    bool saw_template = false;
    // (the lists of a namespace the walk reached, the index of the
    // component after it) — the walk's start first.
    std::vector<std::pair<std::vector<ChildList*>, std::size_t>> anchors{
        {scope, 0}};
    for (const QualComp& c : comps) {
        if (c.args) {
            Node* hit = nullptr;
            // #3165 #1229 — a class template (or specialisation) whose
            // definition is written through a qualified name
            // (`template <class U> struct ns::Q { … };` beside `template
            // <class U> U ns::Q<U>::get() { … }`, or `namespace ns {
            // template <class T> struct O::In { … }; }`) is not in the
            // owner's own lists: with a qualifier of plain names so far,
            // look for it, by the rest of that qualifier, in the lists of
            // each namespace the walk passed through — innermost first.
            const std::size_t k =
                static_cast<std::size_t>(&c - comps.data());
            const bool plain_so_far = !saw_template;
            auto step = [&](const HeadParams* h) {
                if (step_template_id(cur, c.name, *c.args, h, acc, hit)) {
                    return true;
                }
                if (!plain_so_far) return false;
                for (std::size_t a = anchors.size(); a-- > 0;) {
                    const std::size_t j = anchors[a].second;
                    if (j >= k) continue;
                    const std::vector<QualComp> prefix(
                        comps.begin() + static_cast<std::ptrdiff_t>(j),
                        comps.begin() + static_cast<std::ptrdiff_t>(k));
                    if (step_template_id(anchors[a].first, c.name, *c.args,
                                         h, acc, hit, &prefix)) {
                        return true;
                    }
                }
                return false;
            };
            saw_template = true;
            if (head && step(head)) {
                head = inner_head;            // consumed; the member
                inner_head = nullptr;         // template's head is next
            } else if (!step(nullptr)) {
                return false;
            }
            body = hit;
            cur = {&hit->children};
        } else {
            std::vector<ChildList*> next;
            if (!step_plain_name(cur, c.name, next, body)) return false;
            cur = std::move(next);
            if (!body) {
                anchors.emplace_back(
                    cur, static_cast<std::size_t>(&c - comps.data()) + 1);
            }
        }
    }
    if (!body) return false;                  // the last component is a namespace
    if (head || inner_head) return false;     // head never consumed
    if (need_template && !saw_template) return false;
    out = std::move(acc);
    out.body = body;
    out.class_name = comps.back().name;
    return true;
}

// The in-class declarator `decl` names the same member as the
// out-of-line definition's declarator `def`. An ordinary member is a
// `NameRef` compared by text; an operator is an `OperatorName`, asked
// through THE shared predicate (`same_operator_name`, parser/ast.h —
// #1223 r2: `lower_collect` answered the same question with a second
// one of its own). `from` / `to`: the definition's template parameter names
// and the class's, which the target of a conversion function is written in.
bool same_member_name(const Node& decl, const Node& def, const std::vector<std::string_view>& from = {},
                      const std::vector<std::string_view>& to = {}) {
    if (decl.kind != def.kind) return false;
    if (def.kind == NodeKind::NameRef) return decl.text == def.text;
    if (from == to || !conv_target_of_operator_name(def)) return same_operator_name(decl, def);
    const NodePtr renamed = deep_copy(def);
    rename_template_params(*renamed, from, to);
    return same_operator_name(decl, *renamed);
}

// The type `t`, written with the aliases of the class `body`, in the types that they stand for.
void replace_class_aliases(NodePtr& t, const Node& body, int depth) {
    if (!t || depth == 0 || t->kind == NodeKind::QualifiedName) return;
    if (t->kind == NodeKind::NameRef) {
        for (const auto& member : body.children) {
            if (!member || member->children.size() != 2 || !member->children[0] || !member->children[1]) continue;
            const bool is_using = member->kind == NodeKind::UsingAliasDecl;
            if (!is_using && member->kind != NodeKind::TypedefDecl) continue;
            const Node& alias = *member->children[is_using ? 0 : 1];
            if (alias.kind != NodeKind::NameRef || alias.text != t->text) continue;
            t = deep_copy(*member->children[is_using ? 1 : 0]);
            return replace_class_aliases(t, body, depth - 1);
        }
        return;
    }
    for (NodePtr& c : t->children) replace_class_aliases(c, body, depth);
}

// Two conversion functions to one type: `operator V() const;` in the class, where `using V = T;`,
// and `S<T>::operator T() const { … }`.
bool same_conversion_type(const Node& decl, const Node& def, const Node& body,
                          const std::vector<std::string_view>& from, const std::vector<std::string_view>& to) {
    if (!conv_target_of_operator_name(decl) || !conv_target_of_operator_name(def)) return false;
    NodePtr declared = deep_copy(decl), defined = deep_copy(def);
    rename_template_params(*defined, from, to);
    replace_class_aliases(declared, body, 8);
    replace_class_aliases(defined, body, 8);
    return same_operator_name(*declared, *defined);
}

// The bodiless `FuncDecl` in `body` that the out-of-line definition `def`
// of `name` belongs to. Reported through `out`; false when there is no
// unique match. Name + arity decides on its own when it picks out exactly
// one declaration — that path predates #534 and stays tolerant of spelling
// differences the renaming map can't express (an alias, say). A same-arity
// overload set is told apart by the rest of the signature, one part after
// the other: the spelled parameter types; when no declaration is spelled
// like the definition, the types themselves (`speller`, #3337); the
// member's cv- and ref-qualifiers (`S& top();` + `const S& top() const;`,
// [over.load]/2.1-2.2; lower_collect's #944 asks the same of the IR
// route); the trailing requires-clause (`int f() requires A<T>;` + `int
// f() requires B<T>;`, [temp.over.link]/6, #3365). Deliberately
// mutation-free: the caller only rewrites the definition once a target is
// known, so a definition we can't place is left exactly as the parser
// produced it (#514) — a half-rewritten put-back used to register its bare
// name as a namespace-scope function template.
//
// `from` / `to`: the definition's template parameter names and the class's.
//
// `want_alt` widens the accepted declaration kind: the instance-side
// splice (#556) targets a member that may already carry a body, because
// the primary defined it (in class or out of line), so it accepts both
// `FuncDecl` and `FuncDef`.
bool same_member_quals(const Node& a, const Node& b) {
    return (a.keyword_id == KeywordId::Const)
               == (b.keyword_id == KeywordId::Const)
           && a.punct_id == b.punct_id;
}

// Are the types `a` and `b` of a parameter different ones, both of them made of
// built-in types, pointers and references alone? A name may mean anything here.
bool built_in_types_differ(const Node* a, const Node* b, bool top) {
    unsigned cv[2] = {0, 0};
    const Node* t[2] = {a, b};
    for (int i = 0; i < 2; ++i) {
        while (t[i] && t[i]->kind == NodeKind::QualifiedType && !t[i]->children.empty()) {
            cv[i] |= t[i]->keyword_id == KeywordId::Const ? 1u : t[i]->keyword_id == KeywordId::Volatile ? 2u : 4u;
            t[i] = t[i]->children[0].get();
        }
        const Node* leaf = t[i];
        while (leaf && (leaf->kind == NodeKind::QualifiedType || leaf->kind == NodeKind::PointerType
                        || leaf->kind == NodeKind::ReferenceType))
            leaf = leaf->children.empty() ? nullptr : leaf->children[0].get();
        if (!leaf || leaf->kind != NodeKind::BuiltinType || leaf->keyword_id == KeywordId::Auto
            || leaf->keyword_id == KeywordId::Decltype || !leaf->children.empty()) return false;
    }
    if (t[0]->kind != t[1]->kind || (!top && cv[0] != cv[1])) return true;
    if (t[0]->kind == NodeKind::BuiltinType)
        return t[0]->keyword_id != t[1]->keyword_id
            || builtin_identity_modifiers(t[0]->keyword_id, t[0]->type_modifiers)
                   != builtin_identity_modifiers(t[1]->keyword_id, t[1]->type_modifiers);
    if (t[0]->kind == NodeKind::ReferenceType && t[0]->punct_id != t[1]->punct_id) return true;
    return built_in_types_differ(t[0]->children[0].get(), t[1]->children[0].get(), false);
}

void keep_same_params(std::vector<Slot>& found, const Node& def,
                      const std::vector<std::string_view>& from,
                      const std::vector<std::string_view>& to) {
    const std::string want = spell_params(def, from, to);
    keep_only(found, [&](const Slot& slot) {
        return spell_params(*slot.node(), {}, {}) == want;
    });
}

void keep_same_signature(std::vector<Slot>& found, const Node& def,
                         const std::vector<std::string_view>& from,
                         const std::vector<std::string_view>& to) {
    if (found.size() > 1) {
        keep_only(found, [&](const Slot& slot) {
            return same_member_quals(*slot.node(), def);
        });
    }
    if (found.size() > 1) {
        const std::string want = spell_clause(def, from, to);
        keep_only(found, [&](const Slot& slot) {
            return spell_clause(*slot.node(), {}, {}) == want;
        });
    }
}

// Do the qualifiers of two members or two built-in types of their parameters differ? The names of types may be aliases.
bool certainly_another_member(const Node& decl, const Node& def) {
    if (!same_member_quals(decl, def)) return true;
    const auto lists = [](const Node& fn) -> const Node* {
        for (const auto& c : fn.children)
            if (c && c->kind == NodeKind::ParamList) return c.get();
        return nullptr; };
    const Node* const a = lists(decl);
    const Node* const b = lists(def);
    if (!a || !b || a->children.size() != b->children.size()) return false;
    for (std::size_t i = 0; i < a->children.size(); ++i) {
        const Node* const x = a->children[i] && !a->children[i]->children.empty() ? ast_helpers::peel_cv(a->children[i]->children[0].get()) : nullptr;
        const Node* const y = b->children[i] && !b->children[i]->children.empty() ? ast_helpers::peel_cv(b->children[i]->children[0].get()) : nullptr;
        if (x && y && x->kind == NodeKind::BuiltinType && y->kind == NodeKind::BuiltinType
            && x->keyword_id != KeywordId::Auto && y->keyword_id != KeywordId::Auto
            && (x->keyword_id != y->keyword_id
                || builtin_identity_modifiers(x->keyword_id, x->type_modifiers)
                       != builtin_identity_modifiers(y->keyword_id, y->type_modifiers))) return true;
    }
    return false;
}

bool find_splice_target(Node& body, NodeKind want, NodeKind want_alt,
                        const Node& name, const Node& def,
                        const std::vector<std::string_view>& from,
                        const std::vector<std::string_view>& to,
                        Slot& out, const ParamTypeSpeller* speller = nullptr) {
    DefLayout lay;
    if (!def_layout(want, lay)) return false;
    const std::size_t nparams = param_count(def);
    std::vector<Slot> found;
    std::vector<Slot> other_spelling;
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        Slot slot;
        if (!inner_decl_slot(body.children, i, slot)) continue;
        const Node* fn = slot.node();
        if (!fn || (fn->kind != want && fn->kind != want_alt)) continue;
        if (fn->children.size() <= lay.param_idx) continue;
        if (!fn->children[lay.name_idx] || param_count(*fn) != nparams) continue;
        const Node& declared = *fn->children[lay.name_idx];
        if (same_member_name(declared, name, from, to)) {
            found.push_back(slot);
        } else if (same_conversion_type(declared, name, body, from, to)) {
            other_spelling.push_back(slot);
        }
    }
    if (found.empty()) found = std::move(other_spelling);
    keep_only(found, [&](const Slot& slot) { return !declares_another_function(*slot.node(), def); });
    if (found.size() > 1) {
        const std::vector<Slot> overloads = found;
        keep_same_params(found, def, from, to);
        std::string want_types;
        if (found.empty() && speller && canonical_params(def, *speller, want_types)) {
            for (const Slot& slot : overloads) {
                std::string types;
                if (!canonical_params(*slot.node(), *speller, types)) return false;
                if (types == want_types) found.push_back(slot);
            }
        }
        keep_same_signature(found, def, from, to);
    }
    // The definition of another member is none of this one: `int f(int);` and `int S<T>::f(long) { … }`.
    if (found.size() != 1 || certainly_another_member(*found.front().node(), def)) return false;
    out = found.front();
    return true;
}

// The `ParamDecl` children of a function's ParamList, in order.
std::vector<Node*> param_decls(Node& fn) {
    std::vector<Node*> out;
    Node* pl = param_list_of(fn);
    if (!pl) return out;
    for (auto& p : pl->children) {
        if (p && p->kind == NodeKind::ParamDecl) out.push_back(p.get());
    }
    return out;
}

// A default argument spelled on the in-class declaration belongs to the
// function, not to that one declaration — but the splice REPLACES the
// FuncDecl with the FuncDef, so the default has to travel with it or it
// is silently lost (#514). Same append-in-place contract instantiation
// uses: `ParamDecl` grows a third child holding the default expression.
// Run this AFTER `rename_template_params`: the copied expression is
// already spelled in the primary template's parameter names.
void carry_default_args(Node& decl, Node& def) {
    std::vector<Node*> from = param_decls(decl);
    std::vector<Node*> to = param_decls(def);
    if (from.size() != to.size()) return;
    for (std::size_t i = 0; i < from.size(); ++i) {
        const bool decl_has = from[i]->children.size() >= 3
                              && from[i]->children[2];
        const bool def_has = to[i]->children.size() >= 3
                             && to[i]->children[2];
        if (!decl_has || def_has) continue;
        if (to[i]->children.size() != 2) continue;   // unexpected shape
        to[i]->children.push_back(deep_copy(*from[i]->children[2]));
    }
}

void drop_qualifier(NodePtr& n, const std::vector<QualComp>& path);

// The bodiless in-class declaration of a MEMBER TEMPLATE — a
// `TemplateDecl` in `body` wrapping a `FuncDecl` / `CtorDecl` (possibly behind a
// `static`/`inline` `DeclModifierList`). Reported through `out` as the
// `FuncDecl`'s slot, so the splice keeps the in-class head and its
// modifiers and only swaps the bodiless declaration for the definition.
// The head's own parameter names come back in its rename map: the
// definition is free to spell them differently and has to be renamed
// into the declaration's spelling, exactly as for a class-template
// parameter. Matched on name + template-parameter arity + function
// arity, then, among several, on the parameter types and the constraints;
// anything short of a unique hit leaves the definition alone.
struct MemberTemplate {
    Slot slot;
    const Node* tpl = nullptr;
    std::vector<std::string_view> from, to;   // renames the definition
};

bool find_member_template_target(const std::vector<ChildList*>& lists,
                                 const std::vector<QualComp>* of_namespace, const Node& name,
                                 const Node& mem, const Node& def,
                                 const std::vector<std::string_view>& from,
                                 const std::vector<std::string_view>& to,
                                 MemberTemplate& out) {
    const Node& template_params = *mem.children[0];
    const std::vector<std::string_view> mem_from = param_names(template_params);
    const NodeKind want = def.kind == NodeKind::CtorDef ? NodeKind::CtorDecl
                                                        : NodeKind::FuncDecl;
    DefLayout lay;
    def_layout(want, lay);
    std::vector<MemberTemplate> found;
    for (ChildList* const list : lists)
    for (auto& d : *list) {
        if (!d || d->kind != NodeKind::TemplateDecl) continue;
        if (d->children.size() < 2 || !d->children[0]) continue;
        if (d->children[0]->kind != NodeKind::TemplateParamList) continue;
        std::vector<std::string_view> here = param_names(*d->children[0]);
        if (here.size() != template_params.children.size()) continue;
        bool same_head = true;
        for (std::size_t k = 0; k < here.size(); ++k) {
            const Node* a = d->children[0]->children[k].get();
            const Node* b = template_params.children[k].get();
            if (!a || !b || a->kind != b->kind || a->is_pack != b->is_pack)
                same_head = false;
        }
        if (!same_head) continue;
        MemberTemplate m;
        if (!inner_decl_slot(d->children, d->children.size() - 1, m.slot)) continue;
        const Node* fn = m.slot.node();
        if (!fn || fn->kind != want) continue;
        if (fn->children.size() <= lay.param_idx || !fn->children[lay.name_idx]) continue;
        if (param_count(*fn) != param_count(def)) continue;
        m.tpl = d.get();
        m.from = from;
        m.to = to;
        for (std::size_t k = 0; k < here.size(); ++k) {
            if (mem_from[k] == here[k]) continue;
            m.from.push_back(mem_from[k]);
            m.to.push_back(here[k]);
        }
        if (!same_member_name(*fn->children[lay.name_idx], name, m.from, m.to)) continue;
        found.push_back(std::move(m));
    }
    if (found.size() > 1) {
        // For a function of the namespace `b`, `b::E<T>` is `E<T>`; and its return type tells it
        // from another one with the same parameters.
        const auto plain = [&](const Node& fn) {
            NodePtr copy = of_namespace ? deep_copy(fn) : nullptr;
            if (copy) drop_qualifier(copy, *of_namespace);
            return copy;
        };
        const NodePtr own = plain(def);
        const Node& defined = own ? *own : def;
        keep_only(found, [&](const MemberTemplate& m) {
            const NodePtr copy = plain(*m.slot.node());
            const Node& declared = copy ? *copy : *m.slot.node();
            std::string returned, wanted;
            if (of_namespace) spell_type(*declared.children[0], {}, {}, returned);
            if (of_namespace) spell_type(*defined.children[0], m.from, m.to, wanted);
            return returned == wanted
                   && spell_params(declared, {}, {}) == spell_params(defined, m.from, m.to)
                   && same_member_quals(declared, defined)
                   && spell_clause(declared, {}, {}) == spell_clause(defined, m.from, m.to)
                   && spell_head_constraints(*m.tpl, {}, {})
                          == spell_head_constraints(mem, m.from, m.to);
        });
    }
    // A function of a namespace may be declared more than once: the first one, of the file of
    // the definition if there is one.
    if (found.empty() || (found.size() > 1 && !of_namespace)) return false;
    const auto near = std::find_if(found.begin(), found.end(), [&](const MemberTemplate& m) {
        return m.tpl->tu_index == mem.tu_index;
    });
    out = std::move(near == found.end() ? found.front() : *near);
    return true;
}

// `b::E<T>` and `E<T>` are the same in the namespace `b` = `path`.
void drop_qualifier(NodePtr& n, const std::vector<QualComp>& path) {
    for (NodePtr& c : n->children) if (c) drop_qualifier(c, path);
    if (n->kind != NodeKind::QualifiedName || n->children.size() <= path.size()) return;
    for (std::size_t i = 0; i < path.size(); ++i) {
        const Node* const c = n->children[i].get();
        if (!c || c->kind != NodeKind::NameRef || c->text != path[i].name) return;
    }
    if (n->children.size() == path.size() + 1) {
        NodePtr last = std::move(n->children.back());
        n = std::move(last);
    } else {
        n->children.erase(n->children.begin(), n->children.begin() + static_cast<std::ptrdiff_t>(path.size()));
    }
}

// The lists of declarations of the namespace, and of the inline ones in it, that the names `comps`
// lead to from `scope`; empty for another path.
std::vector<ChildList*> namespace_lists(const std::vector<ChildList*>& scope, std::vector<QualComp> comps) {
    // `namespace c = a::b;`
    for (int depth = 0; depth < 8; ++depth) {
        const Node* target = nullptr;
        for (ChildList* const list : scope) for (const NodePtr& d : *list) {
            if (d && d->kind == NodeKind::UsingDirective && d->keyword_id == KeywordId::Namespace
                && d->text == comps.front().name && !d->children.empty()) target = d->children[0].get();
        }
        std::vector<QualComp> path;
        if (!target || !flatten_qualifier(*target, path)) break;
        path.insert(path.end(), comps.begin() + 1, comps.end());
        comps = std::move(path);
    }
    std::vector<ChildList*> cur = scope;
    for (const QualComp& c : comps) {
        std::vector<ChildList*> next;
        Node* cls = nullptr;
        if (c.args || !step_plain_name(cur, c.name, next, cls) || cls) return {};
        for (std::size_t i = 0; i < next.size(); ++i) for (const NodePtr& d : *next[i]) {
            if (d && d->kind == NodeKind::NamespaceDecl && d->keyword_id == KeywordId::Inline
                && d->children.size() == 2 && d->children[1]->kind == NodeKind::NamespaceBody)
                next.push_back(&d->children[1]->children);
        }
        cur = std::move(next);
    }
    return cur;
}

// An out-of-line definition of a member template. Two source shapes
// reach here, and both stack a MEMBER template head over the function:
//
//   struct C { template <class U> int f(U); };
//   template <class U> int C::f(U u) { … }                        (a)
//
//   template <class T> struct C { template <class U> int f(U); };
//   template <class T> template <class U> int C<T>::f(U u) { … }  (b)
//
// (b) nests the two heads, so `decls[i]` is a `TemplateDecl` whose
// declaration is itself a `TemplateDecl` — the parser folds that
// inside-out; for a member class template there is one head more between
// the two. (a) has no class head at all and names its owner with a
// bare `C`. Either way the definition is spliced over the bodiless
// in-class `FuncDecl` (a constructor template's `CtorDecl`, #1110),
// INSIDE the in-class template head, so the member's own parameters keep
// the declaration's spelling. `template <class T> int b::f(T) { … }` with a
// namespace for `b` takes the place of its declaration there in the same way
// (names are looked up by the order of the source, `tu_order`).
//
// Returns true when `decls[i]` was consumed and must be erased.
// Deliberately mutation-free until a target is known (#514).
bool try_merge_member_template(ChildList& decls, std::size_t i,
                               const std::vector<ChildList*>& scope,
                               const std::set<std::string>& spec_leaves) {
    Node& outer = *decls[i];
    if (outer.children.size() < 2 || !outer.children[0] || !outer.children.back()) {
        return false;
    }
    if (outer.children[0]->kind != NodeKind::TemplateParamList) return false;
    const bool nested = outer.children.back()->kind == NodeKind::TemplateDecl;
    const auto is_head = [](const Node& t) {
        return t.children.size() >= 2 && t.children[0] && t.children.back()
            && t.children[0]->kind == NodeKind::TemplateParamList;
    };
    if (nested && !is_head(*outer.children.back())) return false;
    // `template <class T> template <class U> template <class V> int R<T>::In<U>::h(V v)`.
    Node* const second = nested && outer.children.back()->children.back()->kind == NodeKind::TemplateDecl
        ? outer.children.back().get() : nullptr;
    if (second && !is_head(*second->children.back())) return false;
    Node& mem = second ? *second->children.back() : nested ? *outer.children.back() : outer;

    NodePtr* const slot = definition_slot(mem.children.back());
    if (!slot || !defines_function(**slot)) return false;
    Node& def = **slot;
    if ((second || def.kind == NodeKind::CtorDef) && spec_leaves.count(specialized_function_leaf(def))) return false;
    DefLayout lay;
    def_layout(def.kind, lay);
    Node& qn = *def.children[lay.name_idx];
    // Leg (b) is always two components (`C<T>` / `N::C<T>` fold into a
    // single TemplateId); leg (a) spells a namespace inline, so
    // `N::C::get` arrives as three flat NameRefs. The member is always
    // the trailing component.
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) return false;
    for (const auto& c : qn.children) {
        if (!c) return false;
    }
    const std::size_t member_idx = qn.children.size() - 1;
    if (qn.children[member_idx]->kind != NodeKind::NameRef
        && qn.children[member_idx]->kind != NodeKind::OperatorName) return false;

    // Class-template parameters — leg (b) only; leg (a) has none and
    // the rename map for them stays empty. Either way the owner is found
    // by THE owner walk, so a member template of a nested class
    // (`W<T>::In::f`) or of a partial specialisation is reached the
    // same way as `C<T>::f`.
    std::vector<QualComp> comps;
    for (std::size_t k = 0; k < member_idx; ++k) {
        if (!flatten_qualifier(*qn.children[k], comps)) return false;
    }
    HeadParams hp, inner;
    if ((nested && !head_params(outer, hp)) || (second && !head_params(*second, inner))) return false;
    Owner owner;
    const bool of_class = find_owner_body(scope, comps, nested ? &hp : nullptr, false, owner, second ? &inner : nullptr);
    const std::vector<ChildList*> lists = of_class ? std::vector<ChildList*>{&owner.body->children}
        : nested ? std::vector<ChildList*>{} : namespace_lists(scope, comps);
    if (lists.empty()) return false;
    if (param_names(*mem.children[0]).empty()) return false;
    // One rename pass, one concatenated map: [temp.local]/6 forbids a
    // member head from reusing a class parameter's name, so the two
    // halves can never collide on a source name.
    MemberTemplate target;
    if (!find_member_template_target(lists, of_class ? nullptr : &comps, *qn.children[member_idx], mem,
                                     def, owner.from, owner.to, target)) {
        return false;
    }

    // `C<T>::f` → `f`. Hoist the bare name out before overwriting the
    // slot: the assignment destroys the QualifiedName it lives in.
    NodePtr bare_name = std::move(qn.children[member_idx]);
    def.children[lay.name_idx] = std::move(bare_name);
    if (!target.from.empty()) {
        for (std::size_t k = 0; k < def.children.size(); ++k) {
            if (!def.children[k] || (k == lay.name_idx && !conv_target_of_operator_name(*def.children[k]))) continue;
            rename_template_params(*def.children[k], target.from, target.to);
        }
    }
    carry_default_args(*target.slot.node(), def);
    // The type before the name is looked up outside of the namespace: as declared, it is the same.
    if (!of_class) def.children[0] = std::move(target.slot.node()->children[0]);

    NodePtr fn = std::move(*slot);
    ChildList& list = *target.slot.list;
    auto pos = list.erase(list.begin() + static_cast<std::ptrdiff_t>(target.slot.idx));
    list.insert(pos, std::move(fn));
    return true;
}

// `template <class T> T b::v = 4;` for `template <class T> extern T v;` of the namespace `b`: it
// takes the place of the declaration, under the names of its parameters.
bool try_merge_variable_template(ChildList& decls, std::size_t i, const std::vector<ChildList*>& scope) {
    Node& tpl = *decls[i];
    NodePtr* const slot = definition_slot(tpl.children.back());
    if (!slot || (*slot)->kind != NodeKind::VarDecl || (*slot)->children.size() < 2) return false;
    Node& def = **slot;
    const Node* const qn = def.children[1].get();
    if (!def.children[0] || !qn || qn->kind != NodeKind::QualifiedName || qn->children.size() < 2
        || !qn->children.back() || qn->children.back()->kind != NodeKind::NameRef) return false;
    std::vector<QualComp> comps;
    if (!flatten_qualifier(*qn, comps)) return false;
    comps.pop_back();
    HeadParams head;
    if (!head_params(tpl, head)) return false;
    for (ChildList* const list : namespace_lists(scope, comps)) for (const NodePtr& d : *list) {
        HeadParams declared;
        if (!d || d->kind != NodeKind::TemplateDecl || d->children.size() < 2 || !d->children[0]
            || !d->children.back() || !head_params(*d, declared) || !same_head_shape(head, declared)) continue;
        NodePtr* const at = definition_slot(d->children.back());
        if (!at || (*at)->kind != NodeKind::VarDecl || (*at)->children.size() != 2 || !(*at)->children[0]
            || !(*at)->children[1] || !same_member_name(*(*at)->children[1], *qn->children.back())) continue;
        NodePtr name = std::move(def.children[1]->children.back());
        def.children[1] = std::move(name);
        rename_template_params(def, head.names, declared.names);
        // Looked up outside of the namespace, and the same as declared.
        def.children[0] = std::move((*at)->children[0]);
        d->children.back() = std::move(tpl.children.back());
        return true;
    }
    return false;
}

// The definition an explicit specialisation `template <> …` wraps:
// the FuncDef or CtorDef itself, or the one inside the DeclModifierList
// that `inline` / `constexpr` / `consteval` put around it (#1785).
const Node* specialization_func_def(const Node& wrapped) {
    const Node* fn = &wrapped;
    if (fn->kind == NodeKind::DeclModifierList) {
        const Node* inner = nullptr;
        for (auto& c : fn->children) {
            if (!c || c->kind == NodeKind::TokenKw) continue;
            if (inner) return nullptr;
            inner = c.get();
        }
        fn = inner;
    }
    if (!fn || (fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::CtorDef)) return nullptr;
    const bool is_ctor = fn->kind == NodeKind::CtorDef;
    if (fn->children.size() < (is_ctor ? 3 : 4) || !fn->children[is_ctor ? 0 : 1]) return nullptr;
    const Node* const body = is_ctor ? fn->children.back().get() : fn->children[3].get();
    return body && is_function_body(*body) ? fn : nullptr;
}
Node* specialization_func_def(Node& wrapped) {
    return const_cast<Node*>(
        specialization_func_def(static_cast<const Node&>(wrapped)));
}

// The slot of the declarator-id in what `specialization_func_def` finds.
const NodePtr& spec_name_slot(const Node& fn) {
    return fn.children[fn.kind == NodeKind::CtorDef ? 0 : 1];
}

// The `f<args>` of an out-of-line member template specialisation
// `Q::f<args>`: the name slot is `TemplateId(QualifiedName(Q…, f),
// args)`. The member (`f`, or an `OperatorName`) comes back through
// `member`, the qualifier's components through `comps`.
//
// #3165 — with every template argument deduced ([temp.expl.spec]/11,
// `template <> int Q::f(char)`), the name slot is the bare
// `QualifiedName(Q…, f)`; `member_template_spec_position` then decides
// whether `f` names a member template at all.
// The `QualifiedName(Q…, f)` of that name slot: the slot itself when
// the arguments are deduced, else the template-id's head.
const Node& member_template_spec_qualified_name(const Node& fn) {
    const Node& tid = *spec_name_slot(fn);
    return tid.kind == NodeKind::QualifiedName ? tid : *tid.children[0];
}

bool member_template_spec_name(const Node& fn, const Node*& member,
                               std::vector<QualComp>& comps) {
    const Node& tid = *spec_name_slot(fn);
    const bool deduced = tid.kind == NodeKind::QualifiedName;
    if (!deduced
        && (tid.kind != NodeKind::TemplateId || tid.children.size() != 2
            || !tid.children[0] || !tid.children[1]
            || tid.children[1]->kind != NodeKind::TemplateArgList)) {
        return false;
    }
    const Node& qn = member_template_spec_qualified_name(fn);
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) {
        return false;
    }
    for (const auto& c : qn.children) {
        if (!c) return false;
    }
    member = qn.children.back().get();
    if (member->kind != NodeKind::NameRef
        && member->kind != NodeKind::OperatorName) {
        return false;
    }
    for (std::size_t k = 0; k + 1 < qn.children.size(); ++k) {
        if (!flatten_qualifier(*qn.children[k], comps)) return false;
    }
    return !comps.empty();
}

// The index in `members` just past the LAST member template declaring
// `member` — where an in-class explicit specialisation of it goes (in
// the same access section, after the primary it specialises); SIZE_MAX
// when the class declares no member template of that name. For a
// constructor and a conversion function, whose name has the type that
// `T` stands for, the last constructor or conversion function template.
std::size_t member_template_spec_position(const ChildList& members,
                                          const Node& member, bool is_ctor) {
    const bool converts = conv_target_of_operator_name(member) != nullptr;
    std::size_t at = SIZE_MAX;
    for (std::size_t k = 0; k < members.size(); ++k) {
        const Node* d = members[k].get();
        if (!d || d->kind != NodeKind::TemplateDecl || d->children.size() < 2
            || !d->children[0]
            || d->children[0]->kind != NodeKind::TemplateParamList
            || d->children[0]->children.empty()) {
            continue;
        }
        const Node* inner = d->children.back().get();
        if (inner && inner->kind == NodeKind::DeclModifierList) {
            const Node* found = nullptr;
            for (const auto& c : inner->children) {
                if (c && c->kind != NodeKind::TokenKw) found = c.get();
            }
            inner = found;
        }
        if (is_ctor) {
            if (inner && (inner->kind == NodeKind::CtorDef || inner->kind == NodeKind::CtorDecl)) at = k + 1;
            continue;
        }
        if (!inner || (inner->kind != NodeKind::FuncDef
                       && inner->kind != NodeKind::FuncDecl)
            || inner->children.size() < 2 || !inner->children[1]) {
            continue;
        }
        if (converts ? conv_target_of_operator_name(*inner->children[1]) != nullptr
                     : same_member_name(*inner->children[1], member)) at = k + 1;
    }
    return at;
}

// `Q::f<args>` → `f<args>`: the in-class spelling of the specialisation.
// With deduced arguments `Q::f` → `f<>`, the spelled-out form, which the
// scope builder files under the member template with the arguments it
// deduces (`S::g<char>`) — never as a template of no parameters of its
// own, all sharing the key `S::g<>`.
void unqualify_member_template_spec(Node& fn) {
    const std::size_t slot = fn.kind == NodeKind::CtorDef ? 0 : 1;
    Node& tid = *fn.children[slot];
    if (tid.kind == NodeKind::QualifiedName) {
        auto spelled = std::make_unique<Node>();
        spelled->kind = NodeKind::TemplateId;
        spelled->start_loc = tid.start_loc;
        spelled->end_loc = tid.end_loc;
        spelled->tu_index = tid.tu_index;
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        args->start_loc = tid.end_loc;
        args->end_loc = tid.end_loc;
        args->tu_index = tid.tu_index;
        spelled->children.push_back(std::move(tid.children.back()));
        spelled->children.push_back(std::move(args));
        fn.children[slot] = std::move(spelled);
        return;
    }
    Node& qn = *tid.children[0];
    NodePtr bare = std::move(qn.children.back());
    tid.children[0] = std::move(bare);
}

// #1250 — `template <> int S::f<int>(int) { … }`: an explicit
// specialisation of a MEMBER TEMPLATE, defined outside the class whose
// body is in the source (a plain class, one nested in a class or a
// namespace, or an explicit class specialisation `C<int>`). Nothing
// registered it — the scope builder files a specialisation only under a
// bare template-id head (`f<int>`), and its owner is the class — so
// every `s.f(1)` ran the primary's body. It is moved into that class
// body, right after the member template it specialises, as the in-class
// explicit specialisation `template <> int f<int>(int) { … }` (allowed
// there since CWG 727) — which the scope builder files under the
// member template like any other, with the member's class scope around
// its body. A class TEMPLATE's member (`template <> template <> int
// W<int>::f<int>(int)`) has no ClassBody here: that shape goes to the
// instantiator through `member_specialization_of`.
//
// Returns true when `decls[i]` was consumed and must be erased.
// Mutation-free until a target is known (#514).
bool try_merge_member_template_specialization(
        ChildList& decls, std::size_t i,
        const std::vector<ChildList*>& scope) {
    Node& td = *decls[i];
    if (td.children.size() != 2 || !td.children[1]) return false;
    Node* fn = specialization_func_def(*td.children[1]);
    if (!fn) return false;
    const Node* member = nullptr;
    std::vector<QualComp> comps;
    if (!member_template_spec_name(*fn, member, comps)) return false;
    Owner owner;
    if (!find_owner_body(scope, comps, nullptr, false, owner)) return false;
    ChildList& members = owner.body->children;
    const std::size_t at = member_template_spec_position(members, *member, fn->kind == NodeKind::CtorDef);
    if (at == SIZE_MAX) return false;
    unqualify_member_template_spec(*fn);
    NodePtr moved = std::move(decls[i]);
    members.insert(members.begin() + static_cast<std::ptrdiff_t>(at),
                   std::move(moved));
    return true;
}

// The destructors of `body` of the kind `want` or `want_alt`, each behind
// its modifiers (`virtual ~C();`, spliced inside so that they stay
// attached). A class has one, or several prospective ones that differ in
// the requires-clause ([class.dtor]/4); then the one with the clause of
// `def` is meant (#3365). False when no single one is left.
bool find_dtor_splice_target(Node& body, NodeKind want, NodeKind want_alt,
                             const Node& def,
                             const std::vector<std::string_view>& from,
                             const std::vector<std::string_view>& to, Slot& out) {
    std::vector<Slot> found;
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        Slot slot{&body.children, i};
        while (slot.node() && slot.node()->kind == NodeKind::DeclModifierList) {
            ChildList& inner = slot.node()->children;
            std::size_t k = 0;
            while (k < inner.size() && (!inner[k] || inner[k]->kind == NodeKind::TokenKw)) ++k;
            if (k == inner.size()) break;
            slot = Slot{&inner, k};
        }
        const Node* d = slot.node();
        if (d && (d->kind == want || d->kind == want_alt)) found.push_back(slot);
    }
    if (found.size() > 1) {
        const std::string clause = spell_clause(def, from, to);
        keep_only(found, [&](const Slot& slot) {
            return spell_clause(*slot.node(), {}, {}) == clause;
        });
    }
    if (found.size() != 1) return false;
    out = found.front();
    return true;
}

// `template <class T> C<T>::~C() { … }` — the destructor sibling of the
// member-function merge above. Its parse shape is `OutOfLineDtorDef`
// (Qualifier, NameRef, Block, …): no `QualifiedName`, no ParamList, and the
// in-class counterpart it replaces is a `DtorDecl`, not a `FuncDecl`, so
// it gets its own path rather than a `DefLayout` row. Returns the
// `DtorDef` to splice in, or null when the shape doesn't unambiguously
// restate the primary declaration.
NodePtr build_spliced_dtor_def(Node& def,
                               const std::vector<std::string_view>& names,
                               const std::vector<std::string_view>& class_names,
                               std::string_view class_name) {
    // `C<T>::~C` — the destructor name must be the class's own.
    if (def.children[1]->text != class_name) return nullptr;
    NodePtr name = std::move(def.children[1]);
    NodePtr block = std::move(def.children[2]);
    // Only the body can mention the definition's own spelling of the
    // template parameters; the destructor name is the class's name.
    if (names != class_names) rename_template_params(*block, names, class_names);
    auto rep = std::make_unique<Node>();
    rep->kind = NodeKind::DtorDef;
    rep->start_loc = def.start_loc;
    rep->end_loc = def.end_loc;
    rep->is_noexcept = def.is_noexcept;
    rep->children.push_back(std::move(name));
    rep->children.push_back(std::move(block));
    // `C<T>::~C() noexcept(cond) requires A<T>` — the written condition
    // and the requires-clause ride along, after the body, as the dtor
    // rules place them.
    for (std::size_t k = 3; k < def.children.size(); ++k) {
        if (!def.children[k]) continue;
        NodePtr part = std::move(def.children[k]);
        if (names != class_names) rename_template_params(*part, names, class_names);
        rep->children.push_back(std::move(part));
    }
    return rep;
}

// The in-class declaration of the STATIC data member `name` in `body`:
// a `VarDecl` behind a `DeclModifierList` chain that says `static`
// somewhere (`static const int n;`, `static thread_local T t;`).
// Reported as the VarDecl's own slot, so a splice keeps the modifiers.
// `want_bare`: only a declaration without an initialiser — the merge
// pass completes a declaration, and a second initialiser would be a
// redefinition it must not paper over ([basic.def.odr]/1). The
// instance-side member specialisation (`splice_member_specialization`)
// replaces whatever the primary supplied, so it passes false.
bool find_static_var_target(Node& body, std::string_view name,
                            bool want_bare, Slot& out) {
    Slot found;
    std::size_t n = 0;
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        ChildList* list = &body.children;
        std::size_t idx = i;
        Node* d = body.children[i].get();
        bool has_static = false;
        while (d && d->kind == NodeKind::DeclModifierList) {
            ChildList* inner = &d->children;
            Node* next = nullptr;
            std::size_t next_idx = 0;
            for (std::size_t k = 0; k < inner->size(); ++k) {
                Node* c = (*inner)[k].get();
                if (!c) continue;
                if (c->kind == NodeKind::TokenKw) {
                    if (c->keyword_id == KeywordId::Static) has_static = true;
                    continue;
                }
                next = c;
                next_idx = k;
            }
            list = inner;
            idx = next_idx;
            d = next;
        }
        if (!has_static || !d || d->kind != NodeKind::VarDecl) continue;
        if (d->children.size() < 2 || !d->children[1]
            || d->children[1]->kind != NodeKind::NameRef
            || d->children[1]->text != name) {
            continue;
        }
        if (++n > 1) return false;
        found = Slot{list, idx};
    }
    if (n != 1) return false;
    const Node* vd = found.node();
    if (want_bare && vd->children.size() >= 3 && vd->children[2]) return false;
    out = found;
    return true;
}

// #2919 — the in-class declaration an out-of-line member FUNCTION
// definition completes when the class declared that member with a
// function TYPE (`FT m;`, `static decltype(fn) s;`, `virtual FT f;`):
// the parser, which has no lookup, reads it as a VarDecl. It is the
// target only when it is the ONE declaration of that name in `body` —
// no FuncDecl / FuncDef / other declaration of the name — has no
// initializer and no bit-field width, and its type is a name or a
// `decltype` (the spellings that can denote a function type). Reported
// as the VarDecl's own slot, so a splice keeps a `static` / `virtual`
// wrapper.
bool find_function_typed_member_target(Node& body, const Node& name,
                                       Slot& out) {
    if (name.kind != NodeKind::NameRef) return false;
    Slot found;
    std::size_t n = 0;
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        ChildList* list = &body.children;
        std::size_t idx = i;
        Node* d = body.children[i].get();
        while (d && d->kind == NodeKind::DeclModifierList) {
            ChildList* inner = &d->children;
            Node* next = nullptr;
            std::size_t next_idx = 0;
            for (std::size_t k = 0; k < inner->size(); ++k) {
                Node* c = (*inner)[k].get();
                if (!c || c->kind == NodeKind::TokenKw) continue;
                next = c;
                next_idx = k;
            }
            list = inner;
            idx = next_idx;
            d = next;
        }
        if (!d) continue;
        DefLayout lay;
        if (def_layout(d->kind, lay)) {
            if (d->children.size() > lay.name_idx && d->children[lay.name_idx]
                && same_member_name(*d->children[lay.name_idx], name)) {
                return false;   // a function of that name: not this shape
            }
            continue;
        }
        if (d->kind != NodeKind::VarDecl || d->children.size() < 2
            || !d->children[1] || d->children[1]->kind != NodeKind::NameRef
            || d->children[1]->text != name.text) {
            continue;
        }
        if (++n > 1) return false;
        found = Slot{list, idx};
    }
    if (n != 1) return false;
    const Node* vd = found.node();
    if (vd->children.size() != 2 || !vd->children[0]) return false;
    const NodeKind tk = vd->children[0]->kind;
    if (tk != NodeKind::NameRef && tk != NodeKind::QualifiedName
        && tk != NodeKind::DecltypeExpr) {
        return false;
    }
    out = found;
    return true;
}

// The definitions whose type is not that of the declaration in the class.
thread_local std::vector<const Node*>* g_contradicting = nullptr;

bool written_alike(const Node& a, const Node& b) {
    return a.kind == b.kind && a.text == b.text && a.punct_id == b.punct_id && a.keyword_id == b.keyword_id
        && a.int_value == b.int_value && a.children.size() == b.children.size()
        && std::equal(a.children.begin(), a.children.end(), b.children.begin(), [](const NodePtr& x, const NodePtr& y) {
               return x && y ? written_alike(*x, *y) : !x && !y; });
}

template <class Is> bool any_part(const Node& n, const Is& is) {
    return is(n) || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && any_part(*c, is); });
}

// `template <class T> decltype(U<T>::t) U<T>::t = 3;`, where the class says `static T t;`: two types that depend on a
// template parameter are one where they are written alike ([temp.type]/4). The type of the definition names the member, and the
// declaration in the class does not.
bool contradicts_the_declaration(const Node& def, const Node& declared) {
    const Node *const type = def.children[0].get(), *const name = def.children[1].get();
    const Node* const own = !declared.children.empty() ? declared.children[0].get() : nullptr;
    if (!type || !own || !name->children.back()
        || !any_part(*type, [&](const Node& n) { return n.kind == NodeKind::QualifiedName && written_alike(n, *name); })
        || any_part(*own, [&](const Node& n) { return n.kind == NodeKind::NameRef && n.text == name->children.back()->text; }))
        return false;
    if (g_contradicting) g_contradicting->push_back(&def);
    return true;
}

// `template <> decltype(U<int>::t) U<int>::t = 3;`: the type of the declaration in the class, `declared`, takes the place of a
// `decltype` that names the member `name`, for that one would ask the definition for its type.
void name_type_of_the_declaration(NodePtr& type, const Node& name, const Node& declared) {
    if (!type || declared.children.empty() || !declared.children[0]) return;
    if (type->kind == NodeKind::DecltypeExpr && !type->children.empty() && type->children[0]) {
        const Node* operand = type->children[0].get();
        if (operand->kind == NodeKind::CallExpr && !operand->children.empty() && operand->children[0]) operand = operand->children[0].get();
        // `decltype(U<int>().h())` names the member of an object.
        const bool of_object = operand->kind == NodeKind::MemberAccess && operand->children.size() == 2 && name.children.size() == 2
            && operand->children[0] && operand->children[1] && operand->children[0]->kind == NodeKind::CallExpr
            && !operand->children[0]->children.empty() && operand->children[0]->children[0]
            && written_alike(*operand->children[0]->children[0], *name.children[0])
            && written_alike(*operand->children[1], *name.children[1]);
        if (of_object || written_alike(*operand, name)) type = deep_copy(*declared.children[0]);
        return;
    }
    for (NodePtr& part : type->children) name_type_of_the_declaration(part, name, declared);
}

// An out-of-line definition of a STATIC DATA MEMBER whose owner is a
// class template — the primary (`template <class T> int X<T>::n = 1;`),
// a partial specialisation (`template <class T> int X<T*>::n = 2;`) —
// a class nested in either only when no member specialisation could
// name it (the r6 and #2980 notes below) — or an explicit
// class specialisation
// (`int X<long>::n = 3;`, no head). The data-member twin of the
// member-function splice below, through THE same owner walk: the
// definition replaces the in-class declaration INSIDE the owner's
// ClassBody, so every instance of THAT owner substitutes its own copy
// of the initialiser, and an instance of a different specialisation
// never sees it. Before this, lower_collect matched a definition by
// the primary's NAME alone (`find_out_of_line_member_def`), so every
// specialisation's storage was initialised from the first definition
// spelled `X<…>::n` — the primary's — and a dependent initialiser
// (`sizeof(T)`) lowered against no substitution at all.
//
// The definition's declarator type replaces the in-class one: it is the
// same type ([basic.link]/11), and only the definition may complete an
// array bound (`static int a[]; … int X<T>::a[3] = …;`).
bool try_merge_static_member_def(const std::vector<ChildList*>& scope,
                                 NodePtr& slot, const HeadParams* head,
                                 const std::set<std::string>* spec_leaves,
                                 const HeadParams* inner_head = nullptr) {
    Node& def = *slot;
    if (def.children.size() < 2 || !def.children[0] || !def.children[1]) {
        return false;
    }
    Node& qn = *def.children[1];
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) return false;
    const Node* member = qn.children.back().get();
    if (!member || member->kind != NodeKind::NameRef) return false;
    std::vector<QualComp> comps;
    for (std::size_t k = 0; k + 1 < qn.children.size(); ++k) {
        if (!qn.children[k] || !flatten_qualifier(*qn.children[k], comps)) {
            return false;
        }
    }
    // H11 r6 — only an owner that IS a class template (its primary, a
    // partial or an explicit specialisation: the qualifier's LAST
    // component is the template-id). A static of a class NESTED in one
    // (`O<T>::J::n`) keeps the old route: splicing it would make every
    // instance's J carry the primary's definition, and a member
    // specialisation of it (`template <> int O<int>::J::n = 5;`, reached
    // through a base or an alias as often as not) would then lose to it
    // silently — five review rounds of that one edge.
    //
    // #2980 — except when the TU holds no member specialisation that
    // could be one: a specialisation of a static data member is a
    // `template <>` definition ([temp.expl.spec]/1), whatever path —
    // template-id, alias, base — its qualifier takes, so a TU with no
    // `template <>` VarDecl of that member NAME has nothing for the
    // splice to shadow, and every instance's J does carry the
    // primary's definition. Without it the member had no storage at
    // all (a Placeholder at the read). A TU that has one keeps the old
    // route: loud, never the wrong value.
    //
    // #2989 — a static of a member CLASS template (`template <class T>
    // template <class U> int O<T>::I<U>::n = 7;`, `inner_head` = U) is
    // the same splice one head deeper, into the member template's own
    // primary, and is gated the same way: a `template <> template <>
    // int O<int>::I<char>::n` would lose to it.
    if (comps.empty()) return false;
    if (!comps.back().args || inner_head) {
        bool templated_owner = false;
        for (const QualComp& qc : comps) {
            if (qc.args) templated_owner = true;
        }
        if (!templated_owner || !spec_leaves
            || spec_leaves->count(std::string(member->text)) != 0) {
            return false;
        }
    }
    // H11 r8 — and only a TEMPLATED owner (a definition with a head). A
    // static of an EXPLICIT class specialisation (`int X<long>::n =
    // next();`, no head) is no templated entity: it is an ordinary
    // namespace-scope definition, initialised in file order
    // ([basic.start.dynamic]/2) — splicing it into the class ran its
    // initialiser at the class's position. lower_collect.cpp
    // `explicit_spec_static_member_of` binds its storage where it
    // stands, as for a plain class's `int S::n = …;`.
    if (!head) return false;
    Owner owner;
    if (!find_owner_body(scope, comps, head, true, owner, inner_head)) {
        return false;
    }
    Slot target;
    if (!find_static_var_target(*owner.body, member->text, true, target)
        || contradicts_the_declaration(def, *target.node())) {
        return false;
    }
    NodePtr vd = std::move(slot);
    NodePtr bare_name = std::move(qn.children.back());
    vd->children[1] = std::move(bare_name);
    vd->is_out_of_line_static_def = true;
    if (owner.from != owner.to) {
        for (std::size_t k = 0; k < vd->children.size(); ++k) {
            if (k == 1 || !vd->children[k]) continue;
            rename_template_params(*vd->children[k], owner.from, owner.to);
        }
    }
    ChildList& list = *target.list;
    auto pos =
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(target.idx));
    list.insert(pos, std::move(vd));
    return true;
}

// An out-of-line member definition of an explicit CLASS specialization
// (#555):
//
//   template <class T> struct C { … };
//   template <> struct C<int> { C(int); ~C(); int f() const; };
//   C<int>::C(int a) : x(a) { }
//   C<int>::~C() { }
//   int C<int>::f() const { … }
//
// Once the class is explicitly specialized its members are ordinary
// members, so — unlike every shape above — the definition carries NO
// template head of its own; it is a plain namespace-scope definition
// whose qualifier happens to be a `TemplateId`. That qualifier is the
// blind spot #509 named: scope_builder's `out_of_line_owner_scope` and
// the IR's `class_for_qualifier` understand a bare `NameRef` only, so
// without this the specialization keeps its bodiless declarations and
// the call dies with `function 'f' has no body`.
//
// Same equivalence #509 used, one target over: splice the definition
// into the SPECIALIZATION's ClassBody. Both sides spell concrete
// arguments, so there are no template parameters to rename and the two
// rename vectors are handed in empty.
//
// Returns true when the definition was consumed, so the caller's
// `decls[i]` must be erased.
//
// `src` owns the definition and is what gets moved into the class on a
// hit; it is `decls[i]` for the bare form above, and the wrapped
// definition of a `template <>` head for the member-specialization form
// (`template <> int C<int>::f() { … }`, #556) — an explicit
// specialization of a member of an explicitly specialized class, whose
// members are ordinary members even though the definition restates the
// head.
bool try_merge_member_def(const std::vector<ChildList*>& scope, NodePtr& src,
                          const HeadParams* head,
                          const std::set<std::string>* spec_leaves = nullptr,
                          const HeadParams* inner_head = nullptr) {
    if (!src) return false;
    // #2989 — a second (member class template) head under the class
    // template's: `template <class T> template <class U> int
    // O<T>::I<U>::n = 7;` reaches here as the inner TemplateDecl.
    // #3227 — so do its functions, `R<T>::In<U>::In() : u(5) {}` and
    // `int R<T>::In<U>::g(U a) {…}`: the same splice as one head up, with
    // the owner two template-ids deep.
    if (head && spec_leaves && !inner_head
        && src->kind == NodeKind::TemplateDecl) {
        if (src->children.size() < 2 || !src->children[0]
            || src->children[0]->kind != NodeKind::TemplateParamList
            || src->children[0]->children.empty() || !src->children.back()) {
            return false;
        }
        HeadParams inner;
        if (!head_params(*src, inner)) return false;
        if (src->children.back()->kind != NodeKind::VarDecl) {
            return try_merge_member_def(scope, src->children.back(), head,
                                        spec_leaves, &inner);
        }
        return try_merge_static_member_def(scope, src->children.back(), head,
                                           spec_leaves, &inner);
    }
    NodePtr* const slot = definition_slot(src);
    if (!slot) return false;
    Node& def = **slot;
    if (inner_head && def.kind != NodeKind::VarDecl
        && spec_leaves->count(specialized_function_leaf(def)) != 0) {
        return false;
    }

    if (def.kind == NodeKind::OutOfLineDtorDef) {
        // (Qualifier, NameRef, body, [NoexceptSpec], [RequiresClause]) —
        // see `build_spliced_dtor_def`, which carries the last two.
        if (def.children.size() < 3) return false;
        if (!def.children[0] || !def.children[1] || !def.children[2]) return false;
        if (def.children[1]->kind != NodeKind::NameRef) return false;
        if (!is_function_body(*def.children[2])) return false;
        std::vector<QualComp> comps;
        if (!flatten_qualifier(*def.children[0], comps)) return false;
        Owner owner;
        if (!find_owner_body(scope, comps, head, true, owner,
                             inner_head)) return false;
        Slot target;
        if (!find_dtor_splice_target(*owner.body, NodeKind::DtorDecl,
                                     NodeKind::DtorDecl, def, owner.from,
                                     owner.to, target)) return false;
        // A definition of either would be ill-formed, and splicing over
        // one would silently pick a winner.
        if (target.node()->is_defaulted || target.node()->is_deleted) return false;
        NodePtr rep = build_spliced_dtor_def(def, owner.from, owner.to,
                                             owner.class_name);
        if (!rep) return false;
        ChildList& list = *target.list;
        auto pos = list.erase(
            list.begin() + static_cast<std::ptrdiff_t>(target.idx));
        list.insert(pos, std::move(rep));
        return true;
    }

    if (def.kind == NodeKind::VarDecl) {
        return try_merge_static_member_def(scope, *slot, head, spec_leaves,
                                           inner_head);
    }

    const bool is_ctor = def.kind == NodeKind::CtorDef;
    if (!defines_function(def)) return false;
    DefLayout lay;
    def_layout(def.kind, lay);
    Node& qn = *def.children[lay.name_idx];
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) return false;
    const Node* member = qn.children.back().get();
    // `C<T>::f` (NameRef) or `C<T>::operator+=` (OperatorName) — both
    // name a member the class declared bodiless. #552.
    if (!member || (member->kind != NodeKind::NameRef
                    && member->kind != NodeKind::OperatorName)) return false;
    std::vector<QualComp> comps;
    for (std::size_t k = 0; k + 1 < qn.children.size(); ++k) {
        if (!qn.children[k] || !flatten_qualifier(*qn.children[k], comps)) {
            return false;
        }
    }
    Owner owner;
    if (!find_owner_body(scope, comps, head, true, owner,
                             inner_head)) return false;

    // Pick the target BEFORE touching the definition — a miss must leave
    // it exactly as the parser produced it (#514).
    Slot target;
    const NodeKind want = is_ctor ? NodeKind::CtorDecl : NodeKind::FuncDecl;
    bool function_typed = false;
    if (!find_splice_target(*owner.body, want, want, *member, def, owner.from,
                            owner.to, target)) {
        // #2919 — a member declared with a function TYPE (`FT m;` with
        // `typedef int FT(int);`, `decltype(fn) m;`) reads as a VarDecl
        // here, before any lookup. A function definition can complete
        // only a function, so the one member of that name, a bodiless
        // VarDecl whose type is a name or a `decltype`, is its target.
        if (is_ctor || !find_function_typed_member_target(
                           *owner.body, *member, target)) {
            return false;
        }
        function_typed = true;
    }

    if (head && lay.name_idx == 1 && contradicts_the_declaration(def, *target.node())) return false;
    if (!head && lay.name_idx == 1) name_type_of_the_declaration(def.children[0], qn, *target.node());

    // `C<T>::f` → `f`, then move the whole definition (its `const` /
    // `noexcept` / return type / params / body payload intact) into the
    // class.
    NodePtr fn = std::move(*slot);
    // Hoist the bare name out before overwriting the slot: the
    // assignment destroys the QualifiedName the source unique_ptr lives
    // in.
    NodePtr bare_name = std::move(qn.children.back());
    fn->children[lay.name_idx] = std::move(bare_name);
    if (owner.from != owner.to) {
        // Everything but the function's own name slot, unless that names a type.
        for (std::size_t k = 0; k < fn->children.size(); ++k) {
            if (!fn->children[k] || (k == lay.name_idx && !conv_target_of_operator_name(*fn->children[k]))) continue;
            rename_template_params(*fn->children[k], owner.from, owner.to);
        }
    }
    if (!function_typed) carry_default_args(*target.node(), *fn);
    // erase + insert, not assign: `ChildList` caches each child's kind.
    ChildList& list = *target.list;
    auto pos =
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(target.idx));
    list.insert(pos, std::move(fn));
    return true;
}

// Is a name of `to`, which `from` does not have, written in `n`? The renaming of the
// template parameters would make it one of them.
bool renaming_captures(const Node& n, const std::vector<std::string_view>& from,
                       const std::vector<std::string_view>& to) {
    if (n.kind == NodeKind::NameRef
        && std::find(to.begin(), to.end(), n.text) != to.end()
        && std::find(from.begin(), from.end(), n.text) == from.end()) return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && renaming_captures(*c, from, to); });
}

bool is_template_id_then_names(const Node& qn);

// Has the member class template `leaf` a specialization of its own that no instance chooses,
// `template <> template <class U> struct O<int>::P<char>::I { ... };`? The template keeps its
// declaration alone then, and a use of it is refused. The one of `O<int>::I` is put into `O<int>`.
bool specialized_in_an_instance(const std::vector<ChildList*>& scope, std::string_view leaf) {
    const auto is_one = [&](const NodePtr& d) {
        if (!d || d->kind != NodeKind::TemplateDecl || d->children.size() < 2 || !d->children[0]
            || !d->children[0]->children.empty()) return false;
        const Node* n = d->children.back().get();
        if (!n || n->kind != NodeKind::TemplateDecl || n->children.size() < 2 || !n->children[0]
            || n->children[0]->children.empty()) return false;
        n = n->children.back().get();
        if (!n || n->kind != NodeKind::ClassDecl || n->children.empty()) return false;
        n = n->children[0].get();
        if (n && n->kind == NodeKind::TemplateId && !n->children.empty()) n = n->children[0].get();
        return n && n->kind == NodeKind::QualifiedName && !n->children.empty()
            && n->children.back() && n->children.back()->text == leaf && !is_template_id_then_names(*n);
    };
    return std::any_of(scope.begin(), scope.end(), [&](const ChildList* list) {
        return std::any_of(list->begin(), list->end(), is_one);
    });
}

// #1567: a class nested in a class template and defined outside it,
//     template <class T> struct List { struct Node; Node* first; };
//     template <class T> struct List<T>::Node { T value; Node* next; };
// takes the place of its declaration in the class. `slot` holds the definition, for a
// member class template (`template <class T> template <class U> struct O<T>::I { ... };`)
// or a partial specialization of one with the head of the member. True when it was moved.
bool try_merge_member_class(const std::vector<ChildList*>& scope, NodePtr& slot,
                            const HeadParams* head) {
    const bool is_template = slot->kind == NodeKind::TemplateDecl;
    HeadParams inner;
    if (is_template && (slot->children.size() < 2 || !slot->children[0] || !slot->children.back()
                        || !head_params(*slot, inner) || inner.names.empty())) return false;
    Node& def = is_template ? *slot->children.back() : *slot;
    if (def.kind != NodeKind::ClassDecl || def.children.empty() || !def.children[0]
        || !class_body_of(def)) return false;
    const bool partial = is_template && def.children[0]->kind == NodeKind::TemplateId
        && def.children[0]->children.size() == 2;
    NodePtr& name = partial ? def.children[0]->children[0] : def.children[0];
    if (!name || name->kind != NodeKind::QualifiedName || name->children.size() < 2
        || !name->children.back() || name->children.back()->kind != NodeKind::NameRef) return false;
    std::vector<QualComp> comps;
    for (std::size_t k = 0; k + 1 < name->children.size(); ++k)
        if (!name->children[k] || !flatten_qualifier(*name->children[k], comps)) return false;
    Owner owner;
    if (!find_owner_body(scope, comps, head, /*need_template=*/true, owner)) return false;
    const std::string_view leaf = name->children.back()->text;
    if (is_template && specialized_in_an_instance(scope, leaf)) return false;

    // What the class declares under that name.
    Slot declared;                      // the declaration that is completed
    std::vector<std::string_view> from = owner.from, to = owner.to;
    std::size_t after_primary = 0;      // where a partial specialization may stand
    ChildList& members = owner.body->children;
    for (std::size_t i = 0; i < members.size(); ++i) {
        Node* m = members[i].get();
        if (!m || (m->kind == NodeKind::TemplateDecl) != is_template) continue;
        if (is_template) {
            if (m->children.size() < 2 || !m->children[0] || !m->children.back()) continue;
            m = m->children.back().get();
        }
        if (m->kind != NodeKind::ClassDecl || m->children.empty() || !m->children[0]) continue;
        const Node& id = *m->children[0];
        const bool specialization = id.kind == NodeKind::TemplateId && id.children.size() == 2
            && id.children[0] && id.children[1];
        const Node& declared_name = specialization ? *id.children[0] : id;
        if (declared_name.kind != NodeKind::NameRef || declared_name.text != leaf) continue;
        after_primary = i + 1;
        if (specialization != partial) continue;
        std::vector<std::string_view> mine = owner.from, its = owner.to;
        if (is_template) {
            HeadParams here;
            if (!head_params(*members[i], here) || !same_head_shape(here, inner)) {
                if (partial) continue;
                return false;
            }
            mine.insert(mine.end(), inner.names.begin(), inner.names.end());
            its.insert(its.end(), here.names.begin(), here.names.end());
        }
        if (partial) {
            std::string written, stands;
            spell_type(*def.children[0]->children[1], mine, its, written);
            spell_type(*id.children[1], {}, {}, stands);
            if (written != stands || spell_head_constraints(*slot, mine, its)
                                         != spell_head_constraints(*members[i], {}, {})) continue;
        }
        if (class_body_of(*m)) return false;   // defined already
        if (declared.list) continue;
        declared.list = is_template ? &members[i]->children : &members;
        declared.idx = is_template ? members[i]->children.size() - 1 : i;
        from = std::move(mine);
        to = std::move(its);
    }
    if (!declared.list && !(partial && after_primary)) return false;
    // The head in the class stays, with the default arguments.
    Node& moved = is_template && !declared.list ? *slot : def;
    if (from != to && renaming_captures(moved, from, to)) return false;

    NodePtr bare = std::move(name->children.back());
    name = std::move(bare);
    if (from != to) rename_template_params(moved, from, to);
    if (!declared.list) {
        members.insert(members.begin() + static_cast<std::ptrdiff_t>(after_primary), std::move(slot));
        return true;
    }
    NodePtr cls = is_template ? std::move(slot->children.back()) : std::move(slot);
    ChildList& list = *declared.list;
    auto pos = list.erase(list.begin() + static_cast<std::ptrdiff_t>(declared.idx));
    list.insert(pos, std::move(cls));
    return true;
}

std::size_t member_variable_template_position(const ChildList& members, std::string_view name);

// `template <class U> template <class T> int S<U>::v = 1;` for `template <class T> static int v;` in
// the class template `S`, or in an explicit specialization `S<int>` of it: it takes the place of the
// declaration. A partial specialization, `… int S<U>::v<T*> = 2;`, stands in the class after the
// templates `v` that are there. A member class template has a head of its own between the two. (The
// variable template of a plain class is found by its name.)
bool try_merge_member_variable_template(ChildList& decls, std::size_t i,
                                        const std::vector<ChildList*>& scope,
                                        const std::set<std::string>& spec_leaves) {
    HeadParams heads[3];                // outermost first; the last one read is the variable's own
    std::size_t n = 0;
    Node* own = nullptr;
    for (Node* t = decls[i].get(); t->kind == NodeKind::TemplateDecl; t = t->children.back().get()) {
        if (n == 3 || t->children.size() < 2 || !t->children[0] || !t->children.back()
            || !head_params(*t, heads[n]) || heads[n].names.empty()) return false;
        own = t;
        ++n;
    }
    NodePtr* const slot = own ? definition_slot(own->children.back()) : nullptr;
    if (!slot || (*slot)->kind != NodeKind::VarDecl || (*slot)->children.size() < 2
        || !(*slot)->children[0] || !(*slot)->children[1]) return false;
    Node& def = **slot;
    const bool partial = def.children[1]->kind == NodeKind::TemplateId && def.children[1]->children.size() == 2;
    NodePtr& name = partial ? def.children[1]->children[0] : def.children[1];
    if (!name || name->kind != NodeKind::QualifiedName || name->children.size() < 2
        || !name->children.back() || name->children.back()->kind != NodeKind::NameRef) return false;
    const std::string_view leaf = name->children.back()->text;
    std::vector<QualComp> comps;
    for (std::size_t k = 0; k + 1 < name->children.size(); ++k)
        if (!name->children[k] || !flatten_qualifier(*name->children[k], comps)) return false;
    Owner owner;
    if (!find_owner_body(scope, comps, n > 1 ? &heads[0] : nullptr, /*need_template=*/true, owner,
                         n > 2 ? &heads[1] : nullptr)) return false;
    // As for a static data member: a specialization for one instance of the class would lose to it.
    if ((!comps.back().args || n > 2) && spec_leaves.count(std::string(leaf)) != 0) return false;

    ChildList& members = owner.body->children;
    if (partial) {
        const std::size_t at = member_variable_template_position(members, leaf);
        if (at == SIZE_MAX) return false;
        // Its own `T`, where the class has the name `T` for what is `U` here, takes the name `U`.
        std::vector<std::string_view> from = owner.from, to = owner.to;
        std::size_t next_free = 0;
        for (const std::string_view mine : heads[n - 1].names) {
            if (std::find(owner.to.begin(), owner.to.end(), mine) == owner.to.end()
                || std::find(owner.from.begin(), owner.from.end(), mine) != owner.from.end()) continue;
            while (std::find(owner.to.begin(), owner.to.end(), owner.from[next_free]) != owner.to.end()) ++next_free;
            from.push_back(mine);
            to.push_back(owner.from[next_free++]);
        }
        if (renaming_captures(*own, from, to)) return false;
        NodePtr bare = std::move(name->children.back());
        name = std::move(bare);
        if (from != to) rename_template_params(*own, from, to);
        NodePtr moved = std::move(decls[i]);
        while (moved.get() != own) {
            NodePtr next = std::move(moved->children.back());
            moved = std::move(next);
        }
        members.insert(members.begin() + static_cast<std::ptrdiff_t>(at), std::move(moved));
        return true;
    }
    for (const NodePtr& m : members) {
        HeadParams declared;
        if (!m || m->kind != NodeKind::TemplateDecl || m->children.size() < 2 || !m->children[0]
            || !m->children.back() || !head_params(*m, declared) || !same_head_shape(heads[n - 1], declared)) continue;
        NodePtr* const at = definition_slot(m->children.back());
        if (!at || (*at)->kind != NodeKind::VarDecl || (*at)->children.size() < 2 || !(*at)->children[1]
            || !same_member_name(*(*at)->children[1], *name->children.back())) continue;
        if ((*at)->children.size() > 2 && (*at)->children[2]) return false;      // defined in the class
        std::vector<std::string_view> from = owner.from, to = owner.to;
        from.insert(from.end(), heads[n - 1].names.begin(), heads[n - 1].names.end());
        to.insert(to.end(), declared.names.begin(), declared.names.end());
        if (from != to && renaming_captures(def, from, to)) return false;
        NodePtr bare = std::move(name->children.back());
        name = std::move(bare);
        if (from != to) rename_template_params(def, from, to);
        def.is_out_of_line_static_def = true;
        NodePtr moved = std::move(*slot);
        *at = std::move(moved);
        return true;
    }
    return false;
}

// One declaration list (Root or a NamespaceBody).
void process_decl_list(ChildList& decls,
                       const std::vector<ChildList*>& scope,
                       const std::set<std::string>& spec_leaves) {
    std::vector<std::size_t> merged;
    for (std::size_t i = 0; i < decls.size(); ++i) {
        NodePtr& d = decls[i];
        if (!d) continue;
        if (d->kind != NodeKind::TemplateDecl) {
            // A definition with NO template head, qualified through a
            // TemplateId — the member of an explicit class
            // specialization (#555), at any nesting depth (#1934).
            if (try_merge_member_def(scope, d, nullptr) || try_merge_member_class(scope, d, nullptr))
                merged.push_back(i);
            continue;
        }
        if (d->children.size() < 2 || !d->children[0] || !d->children.back()) continue;
        if (d->children[0]->kind != NodeKind::TemplateParamList) continue;
        if (d->children[0]->children.empty()) {
            // `template <> … C<int>::m(…) { … }` — an explicit member
            // specialization (#556). When `C<int>` is ALSO explicitly
            // specialized as a class, this is just #555's shape wearing
            // a head, and the same splice applies. Otherwise there is no
            // ClassBody yet: leave the node alone for
            // `collect_member_specializations` to hand to the
            // instantiator.
            if (try_merge_member_def(scope, d->children[1], nullptr)) {
                merged.push_back(i);
            } else if (try_merge_member_template_specialization(decls, i,
                                                                scope)) {
                merged.push_back(i);   // #1250
            }
            continue;
        }
        // An out-of-line MEMBER template goes in one level deeper —
        // inside the in-class head — so it gets its own path. Runs
        // first: leg (a) reaches here as a lone head over a `C::f`
        // definition, which the class-template path below would read as
        // a malformed one.
        if (try_merge_member_template(decls, i, scope, spec_leaves)
            || try_merge_member_variable_template(decls, i, scope, spec_leaves)
            || try_merge_variable_template(decls, i, scope)) {
            merged.push_back(i);
            continue;
        }
        // A member of a class template: of the primary (`C<T>::f`), of
        // a partial specialisation (`S<T*>::f`, #2142), or of a class
        // nested in either (`W<T>::In::g`, #1874).
        HeadParams hp;
        if (!head_params(*d, hp)) continue;
        if (try_merge_member_def(scope, d->children.back(), &hp, &spec_leaves)
            || try_merge_member_class(scope, d->children.back(), &hp)
            || try_merge_member_class(scope, d, nullptr)) {   // `struct O<int>::I` of `template <> struct O<int>`
            merged.push_back(i);
        }
    }
    for (std::size_t k = merged.size(); k-- > 0;) {
        decls.erase(decls.begin() + static_cast<std::ptrdiff_t>(merged[k]));
    }
}

bool names_any(const Node& n, std::string_view name) {
    if (n.kind == NodeKind::NameRef && n.text == name) return true;
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_any(*c, name); });
}

// Every declaration of a function template has the default arguments of the ones before it, of the
// template's parameters and of the function's ([temp.param], [dcl.fct.default]): they are written
// under its names into each one that has none. `lists`: the declarations of one namespace.
void inherit_default_arguments(const std::vector<ChildList*>& lists) {
    struct Declared {
        Node* tpl;
        Node* fn;
        std::vector<std::string_view> names;   // of the template's parameters, then of the function's
        bool has_default;
    };
    std::map<std::string_view, std::vector<Declared>> by_name;
    for (ChildList* const list : lists) for (const NodePtr& d : *list) {
        Slot slot;
        if (!d || d->kind != NodeKind::TemplateDecl || d->children.size() < 2 || !d->children[0]
            || d->children[0]->kind != NodeKind::TemplateParamList || d->children[0]->children.empty()
            || !inner_decl_slot(d->children, d->children.size() - 1, slot)) continue;
        Node* const fn = slot.node();
        if (!fn || (fn->kind != NodeKind::FuncDecl && fn->kind != NodeKind::FuncDef) || fn->children.size() < 3
            || !fn->children[0] || !fn->children[1] || !param_list_of(*fn)
            || (fn->children[1]->kind != NodeKind::NameRef && fn->children[1]->kind != NodeKind::OperatorName)) continue;
        Declared one{d.get(), fn, {}, false};
        for (const NodePtr& p : d->children[0]->children) {
            one.names.push_back(p ? template_param_name(*p) : std::string_view{});
            one.has_default |= p && ast_helpers::template_param_default(*p);
        }
        for (const Node* const p : param_decls(*fn)) {
            const Node* const name = p->children.size() > 1 ? p->children[1].get() : nullptr;
            one.names.push_back(name && name->kind == NodeKind::NameRef ? name->text : std::string_view{});
            one.has_default |= p->children.size() > 2 && p->children[2];
        }
        by_name[fn->children[1]->text].push_back(std::move(one));
    }
    const auto same_function = [](const Declared& a, const Declared& b) {
        const ChildList& pa = a.tpl->children[0]->children;
        const ChildList& pb = b.tpl->children[0]->children;
        if (a.tpl->tu_index != b.tpl->tu_index || a.names.size() != b.names.size() || pa.size() != pb.size()
            || !same_member_name(*a.fn->children[1], *b.fn->children[1])) return false;
        for (std::size_t i = 0; i < pa.size(); ++i) {
            if (!pa[i] || !pb[i] || pa[i]->kind != pb[i]->kind || pa[i]->is_pack != pb[i]->is_pack) return false;
            if (pa[i]->kind != NodeKind::TemplateTemplateParam) continue;
            std::string ha, hb;
            for (const NodePtr& p : pa[i]->children[0]->children) if (p) ha += std::to_string(static_cast<int>(p->kind)) + (p->is_pack ? "." : ";");
            for (const NodePtr& p : pb[i]->children[0]->children) if (p) hb += std::to_string(static_cast<int>(p->kind)) + (p->is_pack ? "." : ";");
            if (ha != hb) return false;
        }
        std::string ra, rb;
        spell_type(*a.fn->children[0], a.names, b.names, ra);
        spell_type(*b.fn->children[0], {}, {}, rb);
        return ra == rb && spell_params(*a.fn, a.names, b.names) == spell_params(*b.fn, {}, {})
               && spell_clause(*a.fn, a.names, b.names) == spell_clause(*b.fn, {}, {})
               && spell_head_constraints(*a.tpl, a.names, b.names) == spell_head_constraints(*b.tpl, {}, {});
    };
    for (auto& [name, all] : by_name) {
        if (all.size() < 2 || std::none_of(all.begin(), all.end(), [](const Declared& d) { return d.has_default; })) continue;
        std::stable_sort(all.begin(), all.end(), [](const Declared& a, const Declared& b) { return a.fn->tu_order < b.fn->tu_order; });
        for (std::size_t i = 1; i < all.size(); ++i) for (std::size_t k = i; k-- > 0;) {
            Declared& to = all[i];
            const Declared& from = all[k];
            if (!same_function(from, to)) continue;
            // A default that names a parameter without a name in the later declaration stays.
            const auto renamed = [&](const Node& value) -> NodePtr {
                NodePtr copy = deep_copy(value);
                for (std::size_t n = 0; n < to.names.size(); ++n) if (to.names[n].empty() && !from.names[n].empty()
                    && names_any(*copy, from.names[n])) return nullptr;
                rename_template_params(*copy, from.names, to.names);
                return copy;
            };
            const ChildList& theirs = from.tpl->children[0]->children;
            for (std::size_t n = 0; n < theirs.size(); ++n) {
                const Node* const value = ast_helpers::template_param_default(*theirs[n]);
                Node& mine = *to.tpl->children[0]->children[n];
                if (!value || ast_helpers::template_param_default(mine)) continue;
                if (NodePtr copy = renamed(*value)) take_template_argument_default(mine, std::move(copy), n);
            }
            const std::vector<Node*> given = param_decls(*from.fn), own = param_decls(*to.fn);
            for (std::size_t n = 0; n < given.size() && n < own.size(); ++n) {
                if (given[n]->children.size() < 3 || !given[n]->children[2] || own[n]->children.size() != 2) continue;
                if (NodePtr copy = renamed(*given[n]->children[2])) own[n]->children.push_back(std::move(copy));
            }
            break;
        }
    }
}

// `scope` is every declaration list of the namespace `n` belongs to
// (all reopenings, found from the root by name); a namespace the walk
// cannot name (an anonymous one) keeps just its own list.
// `scopes` keeps the lists found, by path: a merged program reopens a
// namespace in every translation unit, and no merge moves a namespace.
using NamespaceLists = std::map<std::vector<std::string_view>, std::vector<ChildList*>>;
void walk(Node& n, Node& root, std::vector<std::string_view>& ns_path,
          bool ns_named, const std::set<std::string>& spec_leaves, NamespaceLists& scopes) {
    if (n.kind == NodeKind::Root || n.kind == NodeKind::NamespaceBody) {
        const auto lists_of_path = [&]() -> const std::vector<ChildList*>& {
            const auto it = scopes.find(ns_path);
            if (it != scopes.end()) return it->second;
            std::vector<ChildList*> scope{&root.children};
            for (std::string_view name : ns_path) {
                std::vector<ChildList*> next;
                Node* cls = nullptr;
                if (!step_plain_name(scope, name, next, cls) || cls) next.clear();
                scope = std::move(next);
                if (scope.empty()) break;
            }
            return scopes.emplace(ns_path, std::move(scope)).first->second;
        };
        std::vector<ChildList*> own{&n.children};
        const std::vector<ChildList*>* scope = ns_named || ns_path.empty() ? &lists_of_path() : &own;
        // Of a namespace without a name, for `inherit_default_arguments`.
        if (scope == &own) scopes[ns_path].push_back(&n.children);
        if (scope->empty()) scope = &own;
        process_decl_list(n.children, *scope, spec_leaves);
    }
    if (n.kind == NodeKind::NamespaceDecl) {
        const bool named = !n.children.empty() && n.children[0]
                           && n.children[0]->kind == NodeKind::NameRef;
        ns_path.push_back(named ? n.children[0]->text : std::string_view{});
        for (auto& c : n.children) {
            if (c) walk(*c, root, ns_path, ns_named && named, spec_leaves, scopes);
        }
        ns_path.pop_back();
        return;
    }
    for (auto& c : n.children) {
        if (c) walk(*c, root, ns_path, ns_named, spec_leaves, scopes);
    }
}

bool member_specialization_of(const Node& d, MemberSpecialization& out);

// `R<1 + 1>::In<char>::c`: an argument that folds after the name it
// stands in leaves the components side by side, where `R<2>::In<char>::c`
// nests what precedes a template-id into its head. The nested form is
// the one everything below reads; a leaf template-id stays as it is.
void nest_name_components(Node& name) {
    if (name.kind != NodeKind::QualifiedName) return;
    for (std::size_t i = 1; i + 1 < name.children.size(); ++i) {
        const Node* c = name.children[i].get();
        if (!c || c->kind != NodeKind::TemplateId || c->children.empty()
            || !c->children[0] || c->children[0]->kind != NodeKind::NameRef) {
            continue;
        }
        NodePtr id = std::move(name.children[i]);
        auto head = std::make_unique<Node>();
        head->kind = NodeKind::QualifiedName;
        head->tu_index = id->tu_index;
        head->start_loc = name.start_loc;
        head->end_loc = id->children[0]->end_loc;
        for (std::size_t k = 0; k < i; ++k) {
            head->children.push_back(std::move(name.children[k]));
        }
        head->children.push_back(std::move(id->children[0]));
        id->start_loc = name.start_loc;
        // erase + insert: `ChildList` caches each child's kind.
        id->children.erase(id->children.begin());
        id->children.insert(id->children.begin(), std::move(head));
        ChildList rest;
        rest.push_back(std::move(id));
        for (std::size_t k = i + 1; k < name.children.size(); ++k) {
            rest.push_back(std::move(name.children[k]));
        }
        name.children = std::move(rest);
        i = 0;
    }
}

// … in the name of every explicit specialisation of the TU.
void nest_specialization_names(Node& n) {
    if (n.kind != NodeKind::TemplateDecl) {
        if (n.kind != NodeKind::Root && n.kind != NodeKind::NamespaceDecl
            && n.kind != NodeKind::NamespaceBody) {
            return;
        }
        for (auto& c : n.children) {
            if (c) nest_specialization_names(*c);
        }
        return;
    }
    Node* d = &n;
    while (d && d->kind == NodeKind::TemplateDecl) {
        if (d->children.size() < 2 || !d->children[0]
            || !d->children[0]->children.empty()) {
            return;
        }
        d = d->children[1].get();
    }
    if (d && d->kind == NodeKind::DeclModifierList) {
        Node* inner = nullptr;
        for (auto& c : d->children) {
            if (c && c->kind != NodeKind::TokenKw) inner = c.get();
        }
        d = inner;
    }
    if (!d) return;
    const std::size_t at = d->kind == NodeKind::ClassDecl
                                   || d->kind == NodeKind::CtorDef
                                   || d->kind == NodeKind::OutOfLineDtorDef
        ? 0 : 1;
    if (at < d->children.size() && d->children[at]) {
        nest_name_components(*d->children[at]);
    }
}

// #2980 — the member NAME of every `template <>` definition of a
// qualified static data member in the TU (`template <> int
// O<int>::J::n = 5;` gives `n`), at any namespace depth. See
// `try_merge_static_member_def`.
void collect_specialized_static_leaves(const Node& n,
                                       std::set<std::string>& out) {
    if (n.kind == NodeKind::TemplateDecl) {
        if (n.children.size() < 2 || !n.children[0]
            || n.children[0]->kind != NodeKind::TemplateParamList
            || !n.children[0]->children.empty()) {
            return;
        }
        // #3337 — one the instantiator places in the instance its
        // qualifier spells replaces the primary's definition there.
        MemberSpecialization placed;
        if (member_specialization_of(n, placed)) return;
        const Node* d = n.children[1].get();
        while (d && d->kind == NodeKind::TemplateDecl
               && d->children.size() >= 2) {
            d = d->children[1].get();   // `template <> template <> …`
        }
        if (d && d->kind == NodeKind::DeclModifierList) {
            const Node* inner = nullptr;
            for (const auto& c : d->children) {
                if (c && c->kind != NodeKind::TokenKw) inner = c.get();
            }
            d = inner;
        }
        // #3227 — a function specialisation `member_specialization_of`
        // does not take: the primary's own definition must not hide that
        // it is missing.
        if (d && n.children[1]->kind == NodeKind::TemplateDecl && d->kind != NodeKind::VarDecl) {
            out.insert(specialized_function_leaf(*d));
            return;
        }
        if (!d || d->kind != NodeKind::VarDecl || d->children.size() < 2
            || !d->children[1]
            || d->children[1]->kind != NodeKind::QualifiedName
            || d->children[1]->children.empty()) {
            return;
        }
        const Node* leaf = d->children[1]->children.back().get();
        if (leaf && leaf->kind == NodeKind::NameRef) {
            out.insert(std::string(leaf->text));
        }
        return;
    }
    if (n.kind != NodeKind::Root && n.kind != NodeKind::NamespaceDecl
        && n.kind != NodeKind::NamespaceBody) {
        return;
    }
    for (const auto& c : n.children) {
        if (c) collect_specialized_static_leaves(*c, out);
    }
}

// `C<int>::m`, `R<int>::In<char>::m` or `C<int>::P::m`: a qualified name
// that starts with the template-id of an instance and goes on with plain
// names — the classes nested in that instance, down to the one the
// member (the last component, of any kind) belongs to.
bool is_template_id_then_names(const Node& qn) {
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) {
        return false;
    }
    for (std::size_t k = 0; k < qn.children.size(); ++k) {
        if (!qn.children[k]) return false;
        if (k == 0 && qn.children[k]->kind != NodeKind::TemplateId) return false;
        if (k > 0 && k + 1 < qn.children.size()
            && qn.children[k]->kind != NodeKind::NameRef) {
            return false;
        }
    }
    return true;
}

// The declaration a (possibly `inline` / `constexpr`) `template <>` head
// wraps, when it is a VarDecl; null otherwise.
const Node* specialization_var_decl(const Node& head_decl) {
    const Node* d = head_decl.children.size() == 2
        ? head_decl.children[1].get() : nullptr;
    while (d && d->kind == NodeKind::DeclModifierList) {
        const Node* inner = nullptr;
        for (const auto& c : d->children) {
            if (!c || c->kind == NodeKind::TokenKw) continue;
            if (inner) return nullptr;
            inner = c.get();
        }
        d = inner;
    }
    return d && d->kind == NodeKind::VarDecl ? d : nullptr;
}

// The `QualifiedName(Q…, vt)` in the declarator-id `Q::vt<args>` of a
// member variable template's specialisation; null for any other head.
const Node* member_variable_template_spec_name(const Node& head_decl) {
    const Node* vd = specialization_var_decl(head_decl);
    if (!vd || vd->children.size() < 2 || !vd->children[1]) return nullptr;
    const Node& tid = *vd->children[1];
    if (tid.kind != NodeKind::TemplateId || tid.children.size() != 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList
        || tid.children[0]->kind != NodeKind::QualifiedName
        || tid.children[0]->children.empty()
        || !tid.children[0]->children.back()
        || tid.children[0]->children.back()->kind != NodeKind::NameRef) {
        return nullptr;
    }
    return tid.children[0].get();
}

// The body of the class nested in `class_decl` that `qn` reaches through
// its components between the first (the instance itself) and the last (the
// member): `W<int>::In::f` is a member of the instance's `In`. Null when a
// step names no nested class with a body, or more than one.
Node* nested_owner_body(Node& class_decl, const Node& qn) {
    Node* body = class_body_of(class_decl);
    for (std::size_t k = 1; body && k + 1 < qn.children.size(); ++k) {
        Node* next = nullptr;
        for (auto& m : body->children) {
            if (!m || m->kind != NodeKind::ClassDecl || m->children.empty()
                || !m->children[0]
                || m->children[0]->kind != NodeKind::NameRef
                || m->children[0]->text != qn.children[k]->text) {
                continue;
            }
            Node* b = class_body_of(*m);
            if (!b) continue;                 // a forward declaration
            if (next) return nullptr;         // ambiguous
            next = b;
        }
        body = next;
    }
    return body;
}

// The function that a member template declares, specifiers aside; null for another template.
const Node* templated_function(const Node& tmpl) {
    const Node* n = tmpl.children.size() == 2 ? tmpl.children[1].get() : nullptr;
    while (n && n->kind == NodeKind::DeclModifierList)
        n = n->children.empty() ? nullptr : n->children.back().get();
    return n && (n->kind == NodeKind::FuncDef || n->kind == NodeKind::FuncDecl) ? n : nullptr;
}

// `template <> template <class U> int C<int>::m(U) {...}` in the instance: `def` takes the place of
// the one member template that has its name, its qualifiers and as many parameters of both kinds.
Node* splice_member_template_of_instance(Node& class_decl, const Node& def) {
    const Node& fn = *templated_function(def);
    const Node& name = *fn.children[1];
    Node* const body = nested_owner_body(class_decl, name);
    Node* target = nullptr;
    for (std::size_t i = 0; body && i < body->children.size(); ++i) {
        Node* const m = body->children[i].get();
        const Node* const f = m && m->kind == NodeKind::TemplateDecl ? templated_function(*m) : nullptr;
        if (!f || f->children.size() < 3 || !f->children[1] || f->children[1]->kind != NodeKind::NameRef
            || f->children[1]->text != name.children.back()->text || !m->children[0]
            || m->children[0]->children.size() != def.children[0]->children.size()
            || param_count(*f) != param_count(fn) || !same_member_quals(*f, fn)) continue;
        if (target) return nullptr;
        target = m;
    }
    if (!target) return nullptr;
    NodePtr copy = deep_copy(fn);
    copy->children[1] = deep_copy(*name.children.back());
    // The specifiers of the declaration in the class, `static` for one, stay.
    Node* around = target;
    while (around->children.back()->kind == NodeKind::DeclModifierList) around = around->children.back().get();
    carry_default_args(*around->children.back(), *copy);
    around->children.pop_back();
    around->children.push_back(std::move(copy));
    ChildList& parts = target->children;
    parts.erase(parts.begin());
    parts.insert(parts.begin(), deep_copy(*def.children[0]));
    return target;
}

// The path `C<int>::M` in the head of the class template definition `tmpl`, `struct C<int>::M {...}` or
// `struct C<int>::M<U*> {...}`. Null for another template.
const Node* member_class_template_path(const Node& tmpl) {
    const Node* const cls = tmpl.children.size() == 2 ? tmpl.children[1].get() : nullptr;
    if (!cls || cls->kind != NodeKind::ClassDecl || cls->children.empty() || !cls->children[0]) return nullptr;
    const Node* path = cls->children[0].get();
    if (path->kind == NodeKind::TemplateId && !path->children.empty()) path = path->children[0].get();
    return path && is_template_id_then_names(*path) && path->children.back()->kind == NodeKind::NameRef ? path : nullptr;
}

// The class template `name` that `tmpl` declares, or a partial specialization of it. Null for another template.
const Node* class_template_named(const Node* tmpl, std::string_view name) {
    const Node* const cls = tmpl && tmpl->kind == NodeKind::TemplateDecl && tmpl->children.size() == 2
        ? tmpl->children[1].get() : nullptr;
    if (!cls || cls->kind != NodeKind::ClassDecl || cls->children.empty() || !cls->children[0]) return nullptr;
    const Node* leaf = cls->children[0].get();
    if (leaf->kind == NodeKind::TemplateId && !leaf->children.empty()) leaf = leaf->children[0].get();
    return leaf && leaf->kind == NodeKind::NameRef && leaf->text == name ? cls : nullptr;
}

// `template <> template <class U> struct C<int>::M {...}` in the instance: `def` takes the place of its member template
// `M`, and the partial specializations that the class template has for `M` are none of this one ([temp.spec.partial.member]/2).
// `struct C<int>::M<U*> {...}` stands beside them.
Node* splice_member_class_template(Node& class_decl, const Node& def) {
    const Node& path = *member_class_template_path(def);
    const std::string_view name = path.children.back()->text;
    Node* const body = nested_owner_body(class_decl, path);
    if (!body) return nullptr;
    ChildList& members = body->children;
    const bool partial = def.children[1]->children[0]->kind == NodeKind::TemplateId;
    NodePtr copy = deep_copy(def);
    Node& head = *copy->children[1];
    if (partial) head.children[0]->children[0] = deep_copy(*path.children.back());
    else head.children[0] = deep_copy(*path.children.back());
    std::size_t first = members.size(), last = members.size();
    for (std::size_t i = 0; i < members.size(); ++i)
        if (class_template_named(members[i].get(), name)) {
            if (first == members.size()) first = i;
            last = i;
        }
    if (first == members.size()) return nullptr;
    Node* const placed = copy.get();
    if (partial) {
        members.insert(members.begin() + static_cast<std::ptrdiff_t>(last + 1), std::move(copy));
        return placed;
    }
    // Its default arguments are those of the declaration in the class.
    const ChildList& declared = members[first]->children[0]->children;
    ChildList& params = copy->children[0]->children;
    std::vector<std::string_view> theirs, ours;
    for (const NodePtr& p : declared) theirs.push_back(p ? template_param_name(*p) : std::string_view{});
    for (const NodePtr& p : params) ours.push_back(p ? template_param_name(*p) : std::string_view{});
    for (std::size_t i = 0; i < params.size() && i < declared.size() && params.size() == declared.size(); ++i) {
        const Node* const value = declared[i] ? ast_helpers::template_param_default(*declared[i]) : nullptr;
        if (!value || !params[i] || ast_helpers::template_param_default(*params[i])) continue;
        NodePtr given = deep_copy(*value);
        rename_template_params(*given, theirs, ours);
        take_template_argument_default(*params[i], std::move(given), i);
    }
    for (std::size_t i = last + 1; i-- > first;)
        if (class_template_named(members[i].get(), name)) members.erase(members.begin() + static_cast<std::ptrdiff_t>(i));
    members.insert(members.begin() + static_cast<std::ptrdiff_t>(first), std::move(copy));
    return placed;
}

// The `template <> R C<int>::m(…) { … }` shape, if `d` is one: the
// qualifier TemplateId and the definition come back through `out`.
// The empty template head is what tells a member SPECIALIZATION from
// the out-of-line member definition of a primary (`template <class T>
// R C<T>::m()`), which `process_decl_list` already merged away.
bool member_specialization_of(const Node& d, MemberSpecialization& out) {
    if (d.kind != NodeKind::TemplateDecl) return false;
    if (d.children.size() < 2 || !d.children[0] || !d.children[1]) return false;
    if (d.children[0]->kind != NodeKind::TemplateParamList) return false;
    if (!d.children[0]->children.empty()) return false;
    // Each specialized enclosing template contributes an empty head.
    // A fully specialized member class template replaces the entire inner
    // instance, keyed by its qualified template-id, not a member of O<int>.
    const Node* innermost = &d;       // the last `template <>` head
    std::size_t heads = 1;
    const Node* nested = d.children[1].get();
    bool multiple_heads = false;
    while (nested && nested->kind == NodeKind::TemplateDecl) {
        if (nested->children.size() != 2 || !nested->children[0]
            || nested->children[0]->kind != NodeKind::TemplateParamList) return false;
        if (!nested->children[0]->children.empty()) {
            // `template <> template <class U> struct C<int>::M {...}`, `struct C<int>::M<U*> {...}`: a member class
            // template of one instance ([temp.expl.spec]/16), and a partial specialization of it.
            if (const Node* const path = member_class_template_path(*nested)) {
                out.qualifier = path->children[0].get();
                out.def = nested;
                return true;
            }
            // `template <> template <class U> int C<int>::m(U) {...}`: the member template of
            // one instance ([temp.expl.spec]/15).
            const Node* const fn = templated_function(*nested);
            const Node* const name = fn && fn->kind == NodeKind::FuncDef && fn->children.size() > 3
                ? fn->children[1].get() : nullptr;
            if (!name || !is_template_id_then_names(*name)
                || name->children.back()->kind != NodeKind::NameRef) return false;
            out.qualifier = name->children[0].get();
            out.def = nested;
            return true;
        }
        multiple_heads = true;
        ++heads;
        innermost = nested;
        nested = nested->children[1].get();
    }
    if (multiple_heads && nested && nested->kind == NodeKind::ClassDecl
        && !nested->children.empty() && nested->children[0]) {
        const Node& name = *nested->children[0];
        const bool qualified_id = name.kind == NodeKind::TemplateId
            && !name.children.empty() && name.children[0]
            && name.children[0]->kind == NodeKind::QualifiedName;
        const bool qualified_leaf = name.kind == NodeKind::QualifiedName
            && !name.children.empty() && name.children.back()
            && name.children.back()->kind == NodeKind::TemplateId;
        if (qualified_id || qualified_leaf) {
            out.qualifier = &name;
            out.def = nested;
            out.replaces_class = true;
            return true;
        }
    }
    // #1250 — `template <> template <> int W<int>::f<int>(int) { … }`:
    // a specialisation of a MEMBER TEMPLATE of one class-template
    // instance. The inner `template <> …` (the definition's own head)
    // is what the instance receives, unqualified, as the in-class
    // explicit specialisation `template <> int f<int>(int) { … }`
    // (`splice_member_specialization`), filed by the scope builder under
    // the instance's member template.
    //
    // #3337 — the qualifier may itself take several heads: in `template
    // <> template <> int R<int>::In<char>::g(char)` both belong to it
    // and `g` is an ordinary member of the instance `R<int>::In<char>`.
    // A member template there has one head more than the qualifier has
    // template-ids; with every argument deduced nothing else tells the
    // two apart, and an enclosing class that is itself explicitly
    // specialised takes no head ([temp.expl.spec]/5), so an equal count
    // leaves it to the class: `splice_member_specialization` looks for
    // the ordinary member first.
    if (multiple_heads && nested) {
        const Node* fn = specialization_func_def(*nested);
        const Node* member = nullptr;
        std::vector<QualComp> comps;
        if (fn && member_template_spec_name(*fn, member, comps)) {
            // #2990 — a member template of a class NESTED in the
            // instance (`W<int>::In::f<int>`): plain class names between
            // the template-id and the member, walked down by
            // `splice_member_specialization`. With every argument
            // deduced (`template <> template <> int W<int>::f(char)`,
            // [temp.expl.spec]/11) the name slot is the bare qualified
            // name itself (#3165's form, under a template-id qualifier).
            const Node& qn = member_template_spec_qualified_name(*fn);
            if (!is_template_id_then_names(qn)) return false;
            std::size_t ids = 0;
            for (const QualComp& qc : comps) {
                if (qc.args) ++ids;
            }
            out.qualifier = qn.children[0].get();
            out.def = innermost;
            out.member_template = heads > ids;
            return true;
        }
        // `template <> template <> constexpr int R<int>::vt<long> = 7;`:
        // a specialisation of a member VARIABLE template, handed over
        // under its own head like a member function template's.
        if (const Node* qn = member_variable_template_spec_name(*innermost)) {
            if (!is_template_id_then_names(*qn)) return false;
            out.qualifier = qn->children[0].get();
            out.def = innermost;
            out.member_template = true;
            out.variable_template = true;
            return true;
        }
    }
    // `inline` / `constexpr` / `consteval` between `template <>` and the
    // declarator wrap the definition in a DeclModifierList (#1785: the
    // wrapped form was never collected, so the primary's body ran
    // silently). Look through it to the one definition it holds, as
    // `try_merge_member_def` does (#1933): the splice keeps the
    // instance's in-class declaration and its specifiers, and a
    // member of a class template specialization must agree with that
    // declaration on `constexpr` ([dcl.constexpr]/1), so only the
    // definition moves.
    const Node* defp = nested;
    if (!defp) return false;
    if (defp->kind == NodeKind::DeclModifierList) {
        const Node* inner = nullptr;
        for (const auto& c : defp->children) {
            if (!c) continue;
            if (c->kind == NodeKind::TokenKw) continue;
            if (inner) return false;
            inner = c.get();
        }
        if (!inner || (inner->kind != NodeKind::FuncDef
                       && inner->kind != NodeKind::VarDecl
                       && inner->kind != NodeKind::CtorDef
                       && inner->kind != NodeKind::OutOfLineDtorDef)) {
            return false;
        }
        defp = inner;
    }
    const Node& def = *defp;
    // A specialized DESTRUCTOR (`template <> C<char>::~C() { … }`), parsed
    // as `OutOfLineDtorDef(TemplateId, NameRef, Block)`: its name must be
    // the class template's own. `splice_member_specialization` replaces
    // the instance's destructor with it.
    if (def.kind == NodeKind::OutOfLineDtorDef) {
        if (def.children.size() < 3 || !def.children[0] || !def.children[1]
            || !def.children[2]
            || def.children[0]->kind != NodeKind::TemplateId
            || def.children[0]->children.empty()
            || !def.children[0]->children[0]
            || def.children[1]->kind != NodeKind::NameRef
            || !is_function_body(*def.children[2])) {
            return false;
        }
        // `C<char>` or `ns::C<char>`: the template's own name is the
        // head's last component.
        const Node* head = def.children[0]->children[0].get();
        if (head->kind == NodeKind::QualifiedName && !head->children.empty()) {
            head = head->children.back().get();
        }
        if (!head || head->kind != NodeKind::NameRef
            || head->text != def.children[1]->text) {
            return false;
        }
        out.qualifier = def.children[0].get();
        out.def = &def;
        return true;
    }
    if (def.kind == NodeKind::ClassDecl && !def.children.empty()
        && def.children[0]) {
        const Node& name = *def.children[0];
        if (!is_template_id_then_names(name)
            || name.children.back()->kind != NodeKind::NameRef) return false;
        out.qualifier = name.children[0].get();
        out.def = &def;
        return true;
    }
    // A specialized STATIC DATA MEMBER ([temp.expl.spec]/14:
    // `template <> int C<char>::n = 4;`) — the VarDecl twin, spliced
    // over the instance's in-class declaration by
    // `splice_member_specialization`.
    if (def.kind == NodeKind::VarDecl) {
        if (def.children.size() < 2 || !def.children[1]) return false;
        const Node& vq = *def.children[1];
        if (!is_template_id_then_names(vq)
            || vq.children.back()->kind != NodeKind::NameRef) return false;
        out.qualifier = vq.children[0].get();
        out.def = &def;
        return true;
    }
    // A member function or a constructor. A constructor is one of the
    // CLASS's only when every head is the qualifier's; with one more
    // (`template <> template <> C<int>::C(int)`) it specialises a
    // constructor template, which nothing here places.
    if (def.kind != NodeKind::FuncDef && def.kind != NodeKind::CtorDef) {
        return false;
    }
    DefLayout lay;
    if (!def_layout(def.kind, lay)) return false;
    if (def.children.size() <= lay.param_idx + 1) return false;
    if (!def.children[lay.name_idx]) return false;
    const Node* body = def.kind == NodeKind::CtorDef
        ? def.children.back().get() : def.children[3].get();
    if (!body || !is_function_body(*body)) return false;
    const Node& qn = *def.children[lay.name_idx];
    if (!is_template_id_then_names(qn)) return false;
    if (qn.children.back()->kind != NodeKind::NameRef
        && (def.kind == NodeKind::CtorDef
            || qn.children.back()->kind != NodeKind::OperatorName)) {
        return false;
    }
    if (def.kind == NodeKind::CtorDef) {
        std::vector<QualComp> comps;
        if (!flatten_qualifier(*qn.children[0], comps)) return false;
        std::size_t ids = 0;
        for (const QualComp& qc : comps) {
            if (qc.args) ++ids;
        }
        if (heads > ids) return false;
    }
    out.qualifier = qn.children[0].get();
    out.def = &def;
    return true;
}

// Declaration lists only: [temp.expl.spec]/2 requires an explicit
// specialization at namespace scope, so there is no reason to descend
// into class bodies or function bodies — and this runs on every
// instantiation round, so the walk stays shallow on purpose.
void collect_walk(const Node& n, std::vector<MemberSpecialization>& out) {
    if (n.kind != NodeKind::Root && n.kind != NodeKind::NamespaceBody) return;
    for (const auto& c : n.children) {
        if (!c) continue;
        MemberSpecialization ms;
        if (member_specialization_of(*c, ms)) {
            out.push_back(ms);
            continue;
        }
        for (const auto& g : c->children) {
            if (g && g->kind == NodeKind::NamespaceBody) collect_walk(*g, out);
        }
    }
}

// The index in `members` just past the last member variable template
// `name`; SIZE_MAX when the class declares none.
std::size_t member_variable_template_position(const ChildList& members,
                                              std::string_view name) {
    std::size_t at = SIZE_MAX;
    for (std::size_t k = 0; k < members.size(); ++k) {
        const Node* d = members[k].get();
        if (!d || d->kind != NodeKind::TemplateDecl || d->children.size() != 2
            || !d->children[0]
            || d->children[0]->kind != NodeKind::TemplateParamList
            || d->children[0]->children.empty()) {
            continue;
        }
        const Node* vd = specialization_var_decl(*d);
        if (vd && vd->children.size() >= 2 && vd->children[1]
            && vd->children[1]->kind == NodeKind::NameRef
            && vd->children[1]->text == name) {
            at = k + 1;
        }
    }
    return at;
}

// #3337 — `R<int>::vt<long>` specialised out of class: copied into the
// instance's class (or the class nested in it that `qn` names) right after
// the member variable template, unqualified, as the in-class explicit
// specialisation the scope builder files under that template.
Node* splice_member_variable_template_spec(Node& class_decl, const Node& def,
                                           const Node& qn) {
    Node* body = nested_owner_body(class_decl, qn);
    if (!body) return nullptr;
    const std::size_t at = member_variable_template_position(
        body->children, qn.children.back()->text);
    if (at == SIZE_MAX) return nullptr;
    NodePtr copy = deep_copy(def);
    Node& tid = *const_cast<Node*>(specialization_var_decl(*copy))->children[1];
    NodePtr bare = std::move(tid.children[0]->children.back());
    tid.children[0] = std::move(bare);
    Node* result = copy.get();
    body->children.insert(
        body->children.begin() + static_cast<std::ptrdiff_t>(at),
        std::move(copy));
    return result;
}

}  // namespace

bool built_in_types_differ(const Node* a, const Node* b) { return built_in_types_differ(a, b, /*top=*/true); }

bool declares_another_function(const Node& declared, const Node& def) {
    const Node* const a = param_list_of(declared);
    const Node* const b = param_list_of(def);
    if (!a || !b) return false;
    if (param_count(declared) != param_count(def)) return true;
    const auto is_function = [](const Node& n) { return n.kind == NodeKind::FuncDecl || n.kind == NodeKind::FuncDef; };
    if (is_function(declared) && is_function(def) && !same_member_quals(declared, def)) return true;
    std::vector<const Node*> types[2];
    for (int i = 0; i < 2; ++i)
        for (const NodePtr& p : (i ? b : a)->children)
            if (p && p->kind == NodeKind::ParamDecl)
                types[i].push_back(p->children.empty() || p->is_pack ? nullptr : p->children[0].get());
    for (std::size_t i = 0; i < types[0].size(); ++i)
        if (types[0][i] && types[1][i] && built_in_types_differ(types[0][i], types[1][i], /*top=*/true)) return true;
    return false;
}

std::vector<const Node*> merge_out_of_line_template_members(Node& root) {
    std::vector<const Node*> contradicting;
    g_contradicting = &contradicting;
    nest_specialization_names(root);
    std::set<std::string> spec_leaves;
    collect_specialized_static_leaves(root, spec_leaves);
    std::vector<std::string_view> ns_path;
    NamespaceLists scopes;
    walk(root, root, ns_path, true, spec_leaves, scopes);
    for (const auto& [path, lists] : scopes) inherit_default_arguments(lists);
    g_contradicting = nullptr;
    return contradicting;
}

// See the header.
void take_template_argument_default(Node& param, NodePtr value, std::size_t index) {
    const bool is_type = param.kind == NodeKind::TemplateTypeParam || param.kind == NodeKind::TemplateTemplateParam;
    if (is_type && value->kind == NodeKind::NameRef && !ast_helpers::template_param_name_node(param)) {
        // `class = D` has a name in the tree (rules/template_decl.cpp).
        static std::deque<std::string> names;
        while (names.size() <= index) names.push_back("__tparam" + std::to_string(names.size()));
        auto name = std::make_unique<Node>();
        name->kind = NodeKind::NameRef;
        name->start_loc = param.start_loc;
        name->end_loc = param.end_loc;
        name->tu_index = param.tu_index;
        name->text = names[index];
        param.children.push_back(std::move(name));
    }
    if (!is_type) while (param.children.size() < 2) param.children.push_back(nullptr);
    param.children.push_back(std::move(value));
}

void collect_member_specializations(const Node& root,
                                    std::vector<MemberSpecialization>& out) {
    collect_walk(root, out);
}

Node* splice_member_specialization(Node& class_decl, const Node& def,
                                   bool member_template_only,
                                   const ParamTypeSpeller* speller) {
    if (class_decl.kind != NodeKind::ClassDecl) return nullptr;
    if (def.kind == NodeKind::ClassDecl && !def.children.empty()
        && def.children[0]) {
        const Node& name = *def.children[0];
        if (name.kind != NodeKind::QualifiedName || name.children.size() < 2
            || !name.children.back()) return nullptr;
        if (Node* owner = nested_owner_body(class_decl, name)) {
            auto& members = owner->children;
            for (std::size_t i = 0; i < members.size(); ++i) {
                const Node* member = members[i].get();
                if (!member || member->kind != NodeKind::ClassDecl
                    || member->children.empty() || !member->children[0]
                    || member->children[0]->kind != NodeKind::NameRef
                    || member->children[0]->text != name.children.back()->text) continue;
                NodePtr replacement = deep_copy(def);
                replacement->children[0] = deep_copy(*name.children.back());
                Node* result = replacement.get();
                auto position = members.erase(members.begin() + static_cast<std::ptrdiff_t>(i));
                members.insert(position, std::move(replacement));
                return result;
            }
        }
        return nullptr;
    }
    if (def.kind == NodeKind::VarDecl) {
        // The static-data-member specialization: replace the instance's
        // substituted declaration (bare, or already carrying the
        // primary's spliced definition) with a copy of this one.
        if (def.children.size() < 2 || !def.children[1]) return nullptr;
        const Node& vq = *def.children[1];
        if (vq.kind != NodeKind::QualifiedName || vq.children.size() < 2
            || !vq.children.back()
            || vq.children.back()->kind != NodeKind::NameRef) {
            return nullptr;
        }
        Node* vbody = nested_owner_body(class_decl, vq);
        if (!vbody) return nullptr;
        Slot vt;
        if (!find_static_var_target(*vbody, vq.children.back()->text, false,
                                    vt)) {
            return nullptr;
        }
        NodePtr vd = deep_copy(def);
        vd->children[1] = deep_copy(*vq.children.back());
        name_type_of_the_declaration(vd->children[0], vq, *vt.node());
        vd->is_out_of_line_static_def = true;
        Node* spliced = vd.get();
        ChildList& vlist = *vt.list;
        auto vpos =
            vlist.erase(vlist.begin() + static_cast<std::ptrdiff_t>(vt.idx));
        vlist.insert(vpos, std::move(vd));
        return spliced;
    }
    if (def.kind == NodeKind::TemplateDecl) {
        // #1250 — the member template's specialisation, under its own
        // `template <>` head: copied in unqualified, right after the
        // instance's member template (see `member_specialization_of`).
        if (def.children.size() != 2 || !def.children[1]) return nullptr;
        if (member_class_template_path(def)) return splice_member_class_template(class_decl, def);
        if (!def.children[0]->children.empty()) return splice_member_template_of_instance(class_decl, def);
        if (const Node* vqn = member_variable_template_spec_name(def)) {
            return splice_member_variable_template_spec(class_decl, def, *vqn);
        }
        const Node* fn = specialization_func_def(*def.children[1]);
        const Node* member = nullptr;
        std::vector<QualComp> comps;
        if (!fn || !member_template_spec_name(*fn, member, comps)) {
            return nullptr;
        }
        // #3337 — with as many heads as template-ids, an ordinary member
        // of the instance (`R<int>::In<char>::g`) unless there is none.
        if (!member_template_only
            && spec_name_slot(*fn)->kind == NodeKind::QualifiedName) {
            if (Node* spliced = splice_member_specialization(
                    class_decl, *fn, false, speller)) {
                return spliced;
            }
        }
        // #2990 — `W<int>::In::f<int>`: down through the instance's
        // nested classes (`member_specialization_of` let only plain
        // names through between the template-id and the member).
        Node* tbody = nested_owner_body(
            class_decl, member_template_spec_qualified_name(*fn));
        if (!tbody) return nullptr;
        const std::size_t at =
            member_template_spec_position(tbody->children, *member, fn->kind == NodeKind::CtorDef);
        if (at == SIZE_MAX) return nullptr;
        NodePtr copy = deep_copy(def);
        unqualify_member_template_spec(*specialization_func_def(*copy->children[1]));
        Node* result = copy.get();
        tbody->children.insert(
            tbody->children.begin() + static_cast<std::ptrdiff_t>(at),
            std::move(copy));
        return result;
    }
    if (def.kind == NodeKind::OutOfLineDtorDef) {
        // The specialized destructor replaces the instance's one (its
        // bodiless declaration, or the primary's definition merged into
        // it), keeping the declaration's own name node and the modifiers
        // around it (`virtual ~C();`).
        Node* dbody = class_body_of(class_decl);
        if (!dbody) return nullptr;
        Slot dt;
        if (!find_dtor_splice_target(*dbody, NodeKind::DtorDecl,
                                     NodeKind::DtorDef, def, {}, {}, dt)
            || dt.node()->is_deleted || dt.node()->children.empty()
            || !dt.node()->children[0]) {
            return nullptr;
        }
        NodePtr copy = deep_copy(def);
        auto rep = std::make_unique<Node>();
        rep->kind = NodeKind::DtorDef;
        rep->start_loc = def.start_loc;
        rep->end_loc = def.end_loc;
        rep->tu_index = def.tu_index;
        rep->is_noexcept = def.is_noexcept;
        rep->children.push_back(deep_copy(*dt.node()->children[0]));
        rep->children.push_back(std::move(copy->children[2]));
        for (std::size_t k = 3; k < copy->children.size(); ++k) {
            if (copy->children[k]) rep->children.push_back(std::move(copy->children[k]));
        }
        Node* spliced = rep.get();
        ChildList& dlist = *dt.list;
        auto dpos =
            dlist.erase(dlist.begin() + static_cast<std::ptrdiff_t>(dt.idx));
        dlist.insert(dpos, std::move(rep));
        return spliced;
    }
    DefLayout lay;
    const bool is_ctor = def.kind == NodeKind::CtorDef;
    if ((def.kind != NodeKind::FuncDef && !is_ctor)
        || !def_layout(def.kind, lay)
        || def.children.size() <= lay.param_idx + 1) return nullptr;
    if (!def.children[lay.name_idx]) return nullptr;
    const Node& qn = *def.children[lay.name_idx];
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) return nullptr;
    if (!qn.children.back()) return nullptr;
    Node* body = nested_owner_body(class_decl, qn);
    if (!body) return nullptr;
    // A constructor is matched under the name the instance's own
    // constructors carry (a class has no others).
    const Node* bare_name = qn.children.back().get();
    if (is_ctor) {
        bare_name = nullptr;
        for (std::size_t i = 0; i < body->children.size() && !bare_name; ++i) {
            Slot slot;
            if (!inner_decl_slot(body->children, i, slot)) continue;
            const Node* c = slot.node();
            if (c && (c->kind == NodeKind::CtorDecl
                      || c->kind == NodeKind::CtorDef)
                && !c->children.empty()) {
                bare_name = c->children[0].get();
            }
        }
        if (!bare_name) return nullptr;
    }
    const NodePtr bare = deep_copy(*bare_name);

    // The instance's members are already substituted, so both sides
    // spell concrete types and there is nothing to rename. The target
    // may be a bodiless FuncDecl (the primary only declared it) or a
    // FuncDef (the primary defined it, in class or out of line — the
    // specialization overrides that body for this instance only).
    Slot target;
    if (!find_splice_target(*body,
                            is_ctor ? NodeKind::CtorDecl : NodeKind::FuncDecl,
                            is_ctor ? NodeKind::CtorDef : NodeKind::FuncDef,
                            *bare, def, {}, {}, target, speller)) {
        return nullptr;
    }
    // Copy, never move: the same specialization has to survive every
    // re-materialisation of the instance.
    NodePtr fn = deep_copy(def);
    fn->children[lay.name_idx] = deep_copy(*bare);
    if (lay.name_idx == 1) name_type_of_the_declaration(fn->children[0], qn, *target.node());
    carry_default_args(*target.node(), *fn);
    // erase + insert, not assign: `ChildList` caches each child's kind.
    Node* spliced = fn.get();
    ChildList& list = *target.list;
    auto pos =
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(target.idx));
    list.insert(pos, std::move(fn));
    return spliced;
}

}  // namespace semantics
