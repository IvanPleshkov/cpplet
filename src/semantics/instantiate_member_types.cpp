// Instances of templates: a type written in the body of a class template and read outside of it — names of
// members, aliases of the class, `decltype` of members.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/aggregate.h"
#include "semantics/instantiate_internal.h"
#include "semantics/types_over_calls.h"

namespace instantiate_internal {
namespace {

// A class-scope alias used as a TEMPLATE ARGUMENT by a SIBLING member
// of the same class template survives substitution verbatim:
//
//   template<class T> struct Box {
//       using iterator     = It<T>;
//       using rev_iterator = Rev<iterator>;   // <- `iterator` is not
//   };                                        //    a template param
//
// `substitute` rewrites template PARAMETERS only, so `Box<int>`'s body
// still spells `Rev<iterator>`. `instantiate_all` then files that as a
// REAL registry entry — a decoy beside the genuine `Rev<It<int>>` —
// whose members carry the primary's dependent spelling. Every consumer
// keying a receiver by that spelling gets a HIT on the decoy (not a
// miss, so the "retry with a fuller spelling" fallbacks never run), and
// `auto i = r.base()` deduces nothing: the local lowers untyped and
// traps at run time. std/list hits this through `using
// const_reverse_iterator = std::reverse_iterator<const_iterator>;`
// (#517 item 3).
//
// Splice the alias's own — already substituted — target in instead, so
// the argument names the same type the alias does. Bounded to keep the
// rewrite from changing any spelling the primary didn't already imply:
// only aliases declared directly in THIS class body are collected, only
// bare-NameRef arguments are rewritten, and only a fully concrete
// target is spliced (a still-dependent one would bake an unbound
// parameter into the key). Nested class bodies are skipped so a
// redeclaration inside one keeps its own meaning.
using ClassScopeAliasMap =
    std::unordered_map<std::string_view, const Node*>;

void collect_class_scope_alias_targets(const Node& body,
                                       ClassScopeAliasMap& out) {
    for (const auto& c : body.children) {
        if (!c) continue;
        // `static` / access wrappers keep the declaration one level
        // down; an alias never carries one, but a DeclModifierList is
        // cheap to look through.
        const Node* d = c.get();
        if (d->kind == NodeKind::DeclModifierList
            && !d->children.empty() && d->children.back()) {
            d = d->children.back().get();
        }
        if (d->kind == NodeKind::UsingAliasDecl
            && d->children.size() >= 2
            && d->children[0] && d->children[1]
            && d->children[0]->kind == NodeKind::NameRef) {
            out[d->children[0]->text] = d->children[1].get();
        } else if (d->kind == NodeKind::TypedefDecl
                   && d->children.size() >= 2
                   && d->children[0] && d->children[1]
                   && d->children[1]->kind == NodeKind::NameRef) {
            out[d->children[1]->text] = d->children[0].get();
        }
    }
}

// True when a TemplateId's head resolves to an ALIAS TEMPLATE
// (`iterator_t<V>`). Such a spelling is not self-contained — it has to
// stay routed through `try_reduce_alias_template_id` / the spelling
// hook, and splicing it into a sibling's argument list re-creates the
// "alias-template-id leaks into IR without a fully-substituted
// underlying type" shape std/ranges' `reverse_view` documents in place
// (tests/std/ranges/reverse_view).

// #707 — the name a (possibly modifier-wrapped) local alias node
// declares, or empty. Same two shapes `collect_class_scope_alias_
// targets` reads: `using X = T;` and `typedef T X;`.
std::string_view local_alias_decl_name(const Node& c) {
    const Node* d = &c;
    if (d->kind == NodeKind::DeclModifierList
        && !d->children.empty() && d->children.back()) {
        d = d->children.back().get();
    }
    if (d->kind == NodeKind::UsingAliasDecl
        && !d->children.empty() && d->children[0]
        && d->children[0]->kind == NodeKind::NameRef) {
        return d->children[0]->text;
    }
    if (d->kind == NodeKind::TypedefDecl
        && d->children.size() >= 2 && d->children[1]
        && d->children[1]->kind == NodeKind::NameRef) {
        return d->children[1]->text;
    }
    return {};
}

// Is `name` a declaration of the class whose pattern is `pattern`? A name the
// pattern spells has no declaration yet; one that came with an argument of the
// instance (`List<Box<Node>>` over a `List` with an alias `Node` of its own) has
// the one of its own scope ([temp.arg.type], [basic.lookup.unqual]).
bool may_name_member_of(const Node& name, const Node& pattern) {
    if (!name.resolved_decl) return true;
    const Scope* s = name.resolved_decl->owning_scope;
    return s && s->kind == ScopeKind::Class && s->owning_decl && s->owning_decl->ast_node == &pattern;
}

void rewrite_sibling_alias_args(Node& n, const ClassScopeAliasMap& aliases,
                                bool is_class_body, const Node& pattern, SymbolTable& st,
                                const std::unordered_set<std::string_view>& shadowed) {
    if (!is_class_body && n.kind == NodeKind::ClassBody) return;
    // #707 — a function-local `using iterator = int;` SHADOWS the
    // class-scope alias from its declaration point to the end of its
    // block: matching by text alone respelled the local's uses with
    // the class target and materialised decoy registry instances.
    // Walk a Block's children in order, growing a scoped copy of the
    // shadow set as local alias declarations pass by.
    if (n.kind == NodeKind::Block) {
        std::unordered_set<std::string_view> local = shadowed;
        for (auto& c : n.children) {
            if (!c) continue;
            rewrite_sibling_alias_args(*c, aliases, false, pattern, st, local);
            std::string_view name = local_alias_decl_name(*c);
            if (!name.empty()) local.insert(name);
        }
        return;
    }
    if (n.kind == NodeKind::TemplateArgList) {
        for (auto& a : n.children) {
            if (!a || a->kind != NodeKind::NameRef) continue;
            if (shadowed.count(a->text)) continue;   // #707
            if (!may_name_member_of(*a, pattern)) continue;
            auto it = aliases.find(a->text);
            if (it == aliases.end() || !it->second) continue;
            const Node& target = *it->second;
            // ONLY a template-id target. That is the shape this fix is
            // about (`using iterator = It<T>;`), and it is the one
            // whose substituted form is a self-contained spelling. A
            // qualified target (`using value_type = typename
            // iterator_traits<It>::value_type;`) must keep going
            // through `try_reduce_qname_member` above — splicing it
            // here re-enters `lower_type`'s alias chase and blows the
            // stack (tests/unit/tree_interp/
            // lower_type_alias_occurs_check).
            if (target.kind != NodeKind::TemplateId) continue;
            if (!args_are_concrete(target)) continue;
            // `using S = add<Q, D<3>>;`: the type that the alias template stands for, when a value is computed there.
            const bool alias = template_id_names_alias_template(target);
            if (alias && !semantics::shows_a_computed_value(target)) continue;
            NodePtr rep = alias ? try_reduce_alias_template_id(target, st) : deep_copy(target);
            if (!rep || rep->kind == NodeKind::QualifiedName) continue;
            rep->start_loc = a->start_loc;
            rep->end_loc = a->end_loc;
            a = std::move(rep);
        }
    }
    for (auto& c : n.children) {
        if (c) rewrite_sibling_alias_args(*c, aliases, false, pattern, st, shadowed);
    }
}

}  // namespace

// Entry point: `tree` is a freshly substituted class-instance body
// (a ClassDecl) of `pattern`. No-op for every other instance kind.
void reduce_sibling_alias_template_args(Node& tree, const Node& pattern, SymbolTable& st) {
    if (tree.kind != NodeKind::ClassDecl) return;
    for (auto& c : tree.children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        ClassScopeAliasMap aliases;
        collect_class_scope_alias_targets(*c, aliases);
        if (aliases.empty()) continue;
        rewrite_sibling_alias_args(*c, aliases, /*is_class_body=*/true, pattern, st, {});
    }
}

// The same reduction restricted to STATIC_ASSERT subtrees in
// concrete code (template bodies skipped wholesale). Two hard-won
// bounds (#546 regressions caught by tests/std/map/insert_returns_
// pair.in): (a) reducing args inside std's PRIMARY template bodies
// bakes wrong spellings into every instance; (b) reducing ordinary
// user code (`pair<map<int,int>::iterator, bool> r = …`) drifts the
// user-side spelling away from the registry key the #546 machinery
// agreed on. A static_assert's condition feeds only the constexpr
// evaluator — no registry key derives from it — so the trait-fold
// spec matching can safely see the reduced form there
// (`is_same_v<duration<float>::rep, float>`, #494).
void reduce_member_alias_args_walk(Node& n, SymbolTable& st,
                                   bool in_static_assert) {
    if (n.kind == NodeKind::TemplateDecl) return;
    const bool sa = in_static_assert
        || n.kind == NodeKind::StaticAssertDecl;
    for (auto& c : n.children) {
        if (!c) continue;
        reduce_member_alias_args_walk(*c, st, sa);
    }
    if (sa) reduce_template_args_of(n, st);
}

namespace {

// The template a specialization or an instance is made from, or the class itself.
const Declaration& template_or_self(const Declaration& d) {
    return d.specialization_of ? *d.specialization_of : d;
}

}  // namespace

// c6f1p — a Declaration naming a class whose member aliases are
// CONCRETE as written: a non-template class that is not nested in a
// template (a class template's member class, a local class of a
// function template) and not a specialization. Anything else declines
// here, which is what every leg did before.
bool names_plain_class(const Declaration& d) {
    if (!d.ast_node || d.ast_node->kind != NodeKind::ClassDecl) return false;
    if (d.is_template || d.template_decl_node || d.specialization_of) {
        return false;
    }
    for (const Scope* s = d.owning_scope; s; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams
            || s->kind == ScopeKind::Function
            || s->kind == ScopeKind::Block) {
            return false;
        }
        if (s->kind == ScopeKind::Class) {
            const Declaration* od = s->owning_decl;
            if (!od || od->is_template || od->template_decl_node
                || od->specialization_of) {
                return false;
            }
        }
    }
    return true;
}

// A class nested in a class or a local one, in the tree of an instance or outside
// any template: its members are concrete as written.
bool is_concrete_nested_class(const Declaration& d) {
    if (!d.ast_node || d.ast_node->kind != NodeKind::ClassDecl || d.is_template
        || d.template_decl_node || d.specialization_of || !d.owning_scope
        || (d.owning_scope->kind != ScopeKind::Class && d.owning_scope->kind != ScopeKind::Block
            && d.owning_scope->kind != ScopeKind::Function)) return false;
    for (const Scope* s = d.owning_scope; s; s = s->parent)
        if (s->kind == ScopeKind::TemplateParams) return false;
    return true;
}
ClassMember class_declares_member(const Declaration& cls,
                                  std::string_view name,
                                  std::vector<const Declaration*>* found) {
    if (name == cls.name) return ClassMember::No;
    const Scope* cs = class_scope_of(cls);
    if (!cs) return ClassMember::No;
    if (const auto* own = cs->find_direct(name)) {
        if (found) found->assign(own->begin(), own->end());
        return own->empty() ? ClassMember::No : ClassMember::Yes;
    }
    std::vector<Declaration*> inherited;
    bool ambiguous = false;
    collect_class_base_members(&cls, name, inherited, ambiguous);
    if (ambiguous) return ClassMember::Ambiguous;
    if (found) found->assign(inherited.begin(), inherited.end());
    return inherited.empty() ? ClassMember::No : ClassMember::Yes;
}

namespace {

// The path `V<int>, R<char>, In` in the shape that `V<int>::R<char>::In` has where it is written: a member template's
// id has the path before it in its head. Two spellings of one type are compared node by node.
NodePtr path_as_written(NodePtr path) {
    if (path->kind != NodeKind::QualifiedName) return path;
    for (std::size_t i = 1; i < path->children.size(); ++i) {
        const Node* const step = path->children[i].get();
        if (!step || step->kind != NodeKind::TemplateId || step->children.size() != 2 || !step->children[0]
            || step->children[0]->kind != NodeKind::NameRef) continue;
        NodePtr head = std::make_unique<Node>();
        head->kind = NodeKind::QualifiedName;
        head->start_loc = path->start_loc;
        head->end_loc = path->end_loc;
        head->tu_index = path->tu_index;
        head->is_global_qualified = path->is_global_qualified;
        NodePtr id = std::move(path->children[i]);
        for (std::size_t k = 0; k < i; ++k) head->children.push_back(std::move(path->children[k]));
        head->children.push_back(std::move(id->children[0]));
        id->children[0] = std::move(head);
        path->children.erase(path->children.begin(), path->children.begin() + static_cast<std::ptrdiff_t>(i));
        path->children[0] = std::move(id);
        path->is_global_qualified = false;
        i = 0;
    }
    if (path->children.size() == 1) return std::move(path->children[0]);
    return path;
}

// c6f1p-k2 — a member alias's target is written in its class's scope
// ([basic.lookup.unqual]/8: a name used in a member declaration is
// looked up in the class, its bases, then the enclosing scopes), but
// `reduce_member_in_class_body` carries it OUT of the class, to where
// `Head::member` was written. Every later resolution of it — the
// resolver's pass over the site, overload resolution of a call in a
// `decltype`, the key speller's `decltype` fold, the lowering of a
// nested class's name — looks from THERE: `char f(); struct Clk {
// static long f(); using dur = decltype(f()); };` reduced `TP<Clk>`'s
// default `Clk::dur` to `decltype(f())` and the call bound the GLOBAL
// `f` (`TP<Clk, char>`); with no global twin it bound nothing at all;
// `using dur = In;` over a nested `In` lowered as a namespace-scope
// `In`. The class-scope binding is spelled into the tree the one way
// that survives every scope: every name the class (or a base)
// declares is qualified by the HEAD the reduction came through
// (`Clk::f()`, `CT<int>::f()`, `Nest::In` — the head is written at the
// use site, so it names the same class there, and a template head's
// qualified lookup finds the INSTANCE's member). The membership test
// is lookup's own (the class scope, then its bases —
// `class_declares_member`), not the node's pin: inside a template no
// pin survives `substitute` for a member, and a plain class's pin is
// only a hint the call's overload resolution re-derives at the new
// site. A name the class does not declare (a namespace-scope entity, a
// template parameter, a lambda's local) is left alone — found from the
// enclosing scopes, as before. Runs AFTER `fold_decltypes_in_class_
// scope`, so a `decltype` it could answer is already a type.
// Refuses (the caller declines, leaving `Head::member` unreduced —
// the pre-c6f1p key) when a class-scope name cannot be carried that
// way: two base paths contribute it, or it is a member of an
// ENCLOSING class (`struct O { static const int s = 1; struct I {
// using t = R<s>; }; };` — `I::s` would not name it).
bool rehome_class_member_names(
        NodePtr& root, const Node& qname, const Declaration& cls,
        const std::unordered_set<std::string_view>& own_names, SymbolTable& st) {
    if (!root) return false;
    if (qname.children.size() < 2) return false;
    // The head components of `qname` (all but its last): the prefix a
    // re-homed name is qualified by.
    const std::size_t head_n = qname.children.size() - 1;
    const bool plain = names_plain_class(cls);
    const bool concrete = plain || is_concrete_nested_class(cls);
    auto qualify = [&](NodePtr leaf, const Declaration* pin, std::size_t used) -> NodePtr {
        auto qn = std::make_unique<Node>();
        qn->kind = NodeKind::QualifiedName;
        qn->start_loc = leaf->start_loc;
        qn->end_loc = leaf->end_loc;
        qn->is_global_qualified = qname.is_global_qualified;
        for (std::size_t i = 0; i < used; ++i) {
            if (!qname.children[i]) return nullptr;
            qn->children.push_back(deep_copy(*qname.children[i]));
        }
        // c6f1p round 4 — the re-homed name carries the pin its WRITTEN
        // twin gets from the resolver: a QualifiedName is stamped on the
        // node itself with the Declaration the whole path names. Without
        // it a head reached through a namespace-scope ALIAS (`ns::K::dur`
        // over `namespace ns { using K = ::Clk; }`) re-homed `In` as
        // `ns::K::In` with its middle component unpinned, and the key
        // spelled that path literally — `H<ns::K::In>` next to
        // `H<Clk::In>`, two instances of one type. Only for a class
        // whose tree is concrete as written: a template's member pins
        // do not survive `substitute`, and the instance's member is
        // found by the head's lookup. A
        // TYPE only: a function member's call is re-resolved by overload
        // resolution at the new site, which a node pin would pre-empt.
        // (`pin` is the name's own pin, read before the walk clears
        // it from the leaf.)
        if (concrete && pin
            && (pin->kind == DeclKind::Type
                || pin->kind == DeclKind::TypeAlias)) {
            qn->resolved_decl = pin;
        }
        qn->children.push_back(std::move(leaf));
        return qn;
    };
    // `cls` and the classes around it that `qname` names: `N` and `Al` for
    // `Al<int>::N::s`; `N` alone for `NI::s` with `using NI = Al<int>::N;`.
    std::vector<const Declaration*> classes{&cls};
    while (!plain && classes.size() < head_n) {
        const Declaration& inner = *classes.back();
        const Node* named = qname.children[head_n - classes.size()].get();
        if (named && named->kind == NodeKind::TemplateId && !named->children.empty())
            named = named->children[0].get();
        const Scope* const around = class_scope_around(inner.owning_scope);
        if (!around || !around->owning_decl || !named || named->kind != NodeKind::NameRef
            || named->text != template_or_self(inner).name) break;
        classes.push_back(around->owning_decl);
    }
    // How far out of `cls` the class of the member `nr` is: 1 for `st` of `Al` in
    // `Al<int>::N`; 0 when no class around `cls` is known to declare it.
    auto levels_out = [&](const Node& nr) -> std::size_t {
        for (std::size_t up = 1; up < classes.size(); ++up) {
            std::vector<const Declaration*> found;
            const ClassMember is = class_declares_member(*classes[up], nr.text, &found);
            if (is == ClassMember::No) continue;
            const bool same = !nr.resolved_decl
                || std::find(found.begin(), found.end(), nr.resolved_decl) != found.end();
            return is == ClassMember::Yes && same ? up : 0;
        }
        return 0;
    };
    // Is this NameRef a class-scope name the walk must re-home?
    // 0 = leave it, -1 = it cannot be carried (refuse), n = yes: a member of
    // `cls` (1) or of the class n - 1 levels out; kByOwnPath = `own_path` is the
    // path of its class.
    constexpr int kByOwnPath = -2;
    std::vector<NodePtr> own_path;
    auto names_a_type = [](const Declaration& d) {
        return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias;
    };
    // The classes around `d`, each with its pin, an instance as its template-id;
    // empty when one has no name.
    auto classes_around = [](const Declaration& d) {
        std::vector<NodePtr> path;
        for (const Scope* s = d.owning_scope; s && s->kind == ScopeKind::Class; s = s->parent) {
            const Declaration* const around = s->owning_decl;
            if (!around || around->name.empty()) return std::vector<NodePtr>{};
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = template_or_self(*around).name;
            name->resolved_decl = &template_or_self(*around);
            if (around->specialization_of) {
                if (!around->specialization_args) return std::vector<NodePtr>{};
                auto id = std::make_unique<Node>();
                id->kind = NodeKind::TemplateId;
                id->children.push_back(std::move(name));
                id->children.push_back(deep_copy(*around->specialization_args));
                name = std::move(id);
            }
            path.insert(path.begin(), std::move(name));
        }
        return path;
    };
    // `t` of `Al : B<int>` before `B<int>` is instantiated: `B<int>::t`.
    auto in_base_without_instance = [&](std::string_view name) {
        for (const Declaration* c = &cls; c;) {
            if (NodePtr base = uninstantiated_base_with_type(st, c, name, nullptr, true)) {
                if (base->kind != NodeKind::QualifiedName) own_path.push_back(std::move(base));
                else for (auto& part : base->children) own_path.push_back(std::move(part));
                return true;
            }
            const Scope* const around = class_scope_around(c->owning_scope);
            c = around ? around->owning_decl : nullptr;
            if (c && class_declares_member(*c, name) != ClassMember::No) break;
        }
        return false;
    };
    // The tree is the target AFTER `substitute`: besides the class's
    // own names it holds the head's ARGUMENTS, spliced in whole — a
    // use-site `value_type` inside `vector<value_type>` is NOT
    // vector's member of that name, and re-homing it would recurse
    // (`vector<value_type>::value_type` → `T` → `value_type` → …).
    // So a PINNED name is judged by its pin's identity, and an
    // unpinned one only when the class's own written target spells
    // it (`own_names`).
    auto verdict = [&](const Node& nr) -> int {
        if (nr.kind != NodeKind::NameRef || nr.text.empty()) return 0;
        const Declaration* pin = nr.resolved_decl;
        // A pin to something that is not a class member at all (a
        // template parameter, a local, a namespace member) is what
        // lookup from inside the class found first; leave it.
        if (pin && pin->owning_scope
            && pin->owning_scope->kind != ScopeKind::Class) {
            return 0;
        }
        if (!pin && !own_names.count(nr.text)) return 0;
        std::vector<const Declaration*> found;
        switch (class_declares_member(cls, nr.text, &found)) {
            case ClassMember::Ambiguous: return -1;
            case ClassMember::Yes:
                if (!pin) return 1;
                for (const Declaration* d : found) {
                    if (d == pin) return 1;
                }
                break;
            case ClassMember::No: break;
        }
        if (const std::size_t out = levels_out(nr)) return static_cast<int>(out) + 1;
        if (!pin) return in_base_without_instance(nr.text) ? kByOwnPath : 0;
        // Pinned to a member of a class that is neither `cls` nor one
        // of its bases. An ENCLOSING class's member (`Head::` would not
        // name it) refuses; any other class's member came in with an
        // argument and stays as it is.
        for (const Scope* sc = cls.owning_scope; sc; sc = sc->parent) {
            if (sc != pin->owning_scope) continue;
            // `Al::M`, however `cls` is named, an instance of a member template of `Al` too; `Al<int>::M` in an
            // instance of `Al`.
            if (names_a_type(*pin) && (concrete || !scope_inside_template(pin->owning_scope)))
                own_path = classes_around(*pin);
            return own_path.empty() ? -1 : kByOwnPath;
        }
        return 0;
    };
    // The injected-class-name of a template's class (`using Self = MC*;`) is the
    // class the head names, `MC<long>`; the name of the template where a
    // template is wanted (`Other<MC>`, [temp.local]/1). In a nested class also
    // the name of a class around it (`typename V::value_type` in `V<T>::It`).
    // 0 = no such name, n = that of the class n - 1 levels out.
    auto injected_level = [&](const Node& nr, const Node& p, std::size_t i,
                              const Node* owner) -> std::size_t {
        if (plain || nr.kind != NodeKind::NameRef || !own_names.count(nr.text)
            || (p.kind == NodeKind::TemplateId && i == 0)) return 0;
        const auto at = std::find_if(classes.begin(), classes.end(), [&](const Declaration* c) {
            return template_or_self(*c).name == nr.text; });
        // A member of a class further in hides it.
        if (at == classes.end() || std::any_of(classes.begin(), at, [&](const Declaration* c) {
                return class_declares_member(*c, nr.text) != ClassMember::No; })) return 0;
        const std::size_t level = static_cast<std::size_t>(at - classes.begin()) + 1;
        const Declaration* const of = &template_or_self(**at);
        if (const Declaration* pin = nr.resolved_decl;
            pin && pin != of && pin != *at && pin->specialization_of != of) return 0;
        if (p.kind != NodeKind::TemplateArgList || !owner) return level;
        const Node* head = owner->children[0].get();
        const Declaration* t = head ? head->resolved_decl : nullptr;
        if (!t && head && head->kind == NodeKind::QualifiedName && !head->children.empty()
            && head->children.back()) t = head->children.back()->resolved_decl;
        const Node* params = t && t->template_decl_node && !t->template_decl_node->children.empty()
            ? t->template_decl_node->children[0].get() : nullptr;
        if (!params || params->children.empty()) return 0;
        const Node* param = params->children[std::min(i, params->children.size() - 1)].get();
        return param && param->kind == NodeKind::TemplateTypeParam ? level : 0;
    };
    bool ok = true;
    std::function<void(Node&, const Node*)> walk_in = [&](Node& p, const Node* owner) {
        auto walk = [&](Node& c) { walk_in(c, &p); };
        for (std::size_t i = 0; i < p.children.size() && ok; ++i) {
            Node* c = p.children[i].get();
            if (!c) continue;
            // Names that are not looked up where they stand: a member
            // after `.` / `->`, a non-first component of a qualified
            // name, a declarator's own name.
            const bool not_a_lookup =
                (p.kind == NodeKind::MemberAccess && i >= 1)
                || (p.kind == NodeKind::QualifiedName && i >= 1)
                || ((p.kind == NodeKind::ParamDecl
                     || p.kind == NodeKind::VarDecl
                     || p.kind == NodeKind::FieldDecl)
                    && i >= 1);
            if (not_a_lookup) {
                if (c->kind != NodeKind::NameRef) walk(*c);
                continue;
            }
            // A template-id (`M<int>`, `mem_tmpl<int>(…)`) is walked
            // like any node: its NAME is child 0 and is qualified in
            // place (`Mtpl::M<int>` is TemplateId(QualifiedName(Mtpl,
            // M), args) — the shape the parser gives a written one),
            // its arguments are looked up where they stand.
            if (c->kind != NodeKind::NameRef) {
                walk(*c);
                continue;
            }
            const std::size_t level = injected_level(*c, p, i, owner);
            const bool injected = level != 0;
            const int v = injected ? static_cast<int>(level) : verdict(*c);
            if (v == kByOwnPath) {
                std::vector<NodePtr> path = std::move(own_path);
                own_path.clear();
                if (p.kind != NodeKind::QualifiedName) {
                    auto qn = std::make_unique<Node>();
                    qn->kind = NodeKind::QualifiedName;
                    qn->start_loc = c->start_loc;
                    qn->end_loc = c->end_loc;
                    qn->resolved_decl = c->resolved_decl;
                    qn->children = std::move(path);
                    qn->children.push_back(std::move(p.children[i]));
                    p.children[i] = std::move(qn);
                    continue;
                }
                p.children.insert(p.children.begin(), std::make_move_iterator(path.begin()),
                                  std::make_move_iterator(path.end()));
                return;
            }
            if (v < 0) {
                ok = false;
                return;
            }
            if (v == 0) continue;
            // The components of the head that name the class.
            const std::size_t used = head_n + 1 - static_cast<std::size_t>(v);
            // The name keeps no pin: qualified lookup from the head
            // re-derives it (inside a template the pin, if any, names
            // the PRIMARY's member).
            const Declaration* const was_pinned = c->resolved_decl;
            c->resolved_decl = nullptr;
            c->is_dependent = false;
            if (p.kind == NodeKind::QualifiedName && i == 0) {
                // The FIRST component of a qualified name (`In::x`):
                // the head is spliced in front of it, one path.
                std::vector<NodePtr> front;
                for (std::size_t h = 0; h < used; ++h) {
                    if (!qname.children[h]) {
                        ok = false;
                        return;
                    }
                    front.push_back(deep_copy(*qname.children[h]));
                }
                if (front.size() > 1) {
                    NodePtr path = std::make_unique<Node>();
                    path->kind = NodeKind::QualifiedName;
                    path->start_loc = p.start_loc;
                    path->end_loc = p.end_loc;
                    path->children = std::move(front);
                    path = path_as_written(std::move(path));
                    front.clear();
                    if (path->kind != NodeKind::QualifiedName) front.push_back(std::move(path));
                    else for (auto& part : path->children) front.push_back(std::move(part));
                }
                if (injected) p.children.erase(p.children.begin());
                p.children.insert(p.children.begin(),
                                  std::make_move_iterator(front.begin()),
                                  std::make_move_iterator(front.end()));
                if (qname.is_global_qualified) p.is_global_qualified = true;
                // Every later component is a member name, not a lookup.
                return;
            }
            NodePtr q = qualify(std::move(p.children[i]), was_pinned, used);
            if (q && injected) {
                q->children.pop_back();
                q->resolved_decl = nullptr;
                if (q->children.size() == 1 && !q->is_global_qualified) {
                    NodePtr head = std::move(q->children[0]);
                    q = std::move(head);
                }
            }
            if (!q) {
                ok = false;
                return;
            }
            p.children[i] = path_as_written(std::move(q));
        }
    };
    // The target itself may BE the name (`using dur = In;`): walk it
    // as the one child of a neutral holder, so the root is qualified
    // by the same rule as every name inside it.
    Node holder;
    holder.kind = NodeKind::TemplateArgList;
    holder.children.push_back(std::move(root));
    walk_in(holder, nullptr);
    root = std::move(holder.children[0]);
    return ok;
}

// c6f1p-k2 — the `decltype` half of carrying a member alias's target
// out of its class: `decltype(f())` asks for the type of an
// expression that only has its meaning in the class's scope, so it is
// answered THERE, by the one authority for "what type does this
// `decltype` denote" (deduce_decltype.cpp `infer_decltype_type`, #1203 — the
// same call the key speller's hook makes, `try_reduce_decltype_arg`,
// only with the class's own scope instead of none). What it cannot
// answer — a dependent operand, a placeholder, a type still naming a
// template parameter, a shape no contract spells — stays a
// `decltype`, and `rehome_class_member_names` still qualifies its
// class-scope names, so a later answer is looked up from the right
// class too.
void fold_decltypes_in_class_scope(NodePtr& slot, SymbolTable& st,
                                   const Scope* scope) {
    if (!slot) return;
    Node& n = *slot;
    if (n.kind == NodeKind::DecltypeExpr && !has_dependent(n)) {
        if (NodePtr ty = infer_decltype_type(n, st, scope)) {
            std::function<bool(const Node&)> has_auto =
                [&](const Node& t) -> bool {
                if (t.kind == NodeKind::BuiltinType
                    && t.keyword_id == KeywordId::Auto) {
                    return true;
                }
                for (const auto& c : t.children) {
                    if (c && has_auto(*c)) return true;
                }
                return false;
            };
            std::string probe;
            if (!has_auto(*ty) && !has_dependent(*ty)
                && canonical::spell(*ty, probe, st.target_info()) && !probe.empty()) {
                ty->start_loc = n.start_loc;
                ty->end_loc = n.end_loc;
                slot = std::move(ty);
                return;
            }
        }
    }
    for (auto& c : n.children) fold_decltypes_in_class_scope(c, st, scope);
}

// #2755 — a member alias of a class TEMPLATE whose target is
// `decltype(m)` for a data member `m` of that class (`template<class T>
// struct S { T a; using A = decltype(a); };`): an unparenthesized
// id-expression naming a member denotes the member's DECLARED type
// ([dcl.type.decltype]/1.3), which is written in the primary's (or the
// selected partial specialization's) own parameters — exactly what the
// head's `mapping` binds. So `S<int>::A` is the primary's answer for
// `decltype(a)` (`T`) substituted (`int`). Before this the target was
// carried out as `decltype(S<int>::a)` with the member name unpinned
// (`rehome_class_member_names`), which nothing answered: a pick over it
// (`Tag<S<int>::A>`) took the primary, silently. Declined — the target
// stays as before — when the name is not the class's own single
// variable (`decltype(::a)` names none), when the declared type still
// needs deduction or holds a name the class declares (it would leave
// its class unqualified), or when the substituted type is still
// dependent or unspellable.
bool names_only_outside_class(const Node& t, const Scope* cs) {
    if (t.kind == NodeKind::NameRef) {
        const Declaration* d = t.resolved_decl;
        if (!d) return false;
        for (const Scope* s = d->owning_scope; s; s = s->parent) {
            if (s == cs) return false;
        }
    }
    for (const auto& c : t.children) {
        if (c && !names_only_outside_class(*c, cs)) return false;
    }
    return true;
}

// Wave d13 residue — a member's declared type substituted by the head's
// mapping can still be a member alias of the argument (`typename T::x
// m;` read through `D1<HL>` is `HL::x`): its last component has no pin
// (the resolver could not bind a member of a parameter), so it names no
// type outside the class until reduced the way the key reduces it
// (`try_reduce_qname_member`: `HL::x` -> `long`), wherever it sits
// (`HL::x*`, `const HL::x&`). A name that does not reduce, fully, is
// left as it was.
NodePtr reduce_substituted_member_type(NodePtr t, SymbolTable& st) {
    if (!t) return t;
    if (t->kind == NodeKind::QualifiedName) {
        NodePtr r = try_reduce_qname_member(*t, st);
        if (r && tree_is_fully_reduced(*r, &st)) return r;
        // #3150 — `typename T::In in;` read through `D<HL>` is `HL::In`,
        // a member CLASS: nothing to reduce, but its leaf was never
        // pinned (the resolver could not bind a member of a
        // parameter), so it named no type. Pin it to the one class of
        // that name declared directly in the (non-template) class the
        // qualifier is pinned to; anything else stays unpinned.
        if (t->children.size() == 2 && t->children[0] && t->children[1]
            && t->children[0]->kind == NodeKind::NameRef
            && t->children[1]->kind == NodeKind::NameRef
            && !t->children[1]->resolved_decl) {
            const Declaration* q = t->children[0]->resolved_decl;
            const Scope* qs = q && q->kind == DeclKind::Type && !q->is_template
                    && q->ast_node && q->ast_node->kind == NodeKind::ClassDecl
                ? class_scope_of(*q) : nullptr;
            const auto* hit = qs ? qs->find_direct(t->children[1]->text)
                                 : nullptr;
            const Declaration* leaf = hit && hit->size() == 1
                ? hit->front() : nullptr;
            // A class TEMPLATE too: named without arguments it can only
            // be a template template argument (`Other<T::template mt>`
            // read through `D<HL>` is `Other<HL::mt>`).
            if (leaf && leaf->kind == DeclKind::Type
                && leaf->owning_scope == qs && leaf->ast_node
                && leaf->ast_node->kind == NodeKind::ClassDecl) {
                t->children[1]->resolved_decl = leaf;
                if (!t->resolved_decl) t->resolved_decl = leaf;
            }
        }
        return t;
    }
    // #3150 — `int arr[T::N];` read through `D<HL>` is `int[HL::N]`,
    // whose bound names a static data member that was never pinned:
    // pin a copy's leaf to the one variable of that name declared
    // directly in the (non-template) class the qualifier is pinned to
    // and keep the bound only when it folds to a literal (`int[3]`).
    if (t->kind == NodeKind::ArrayType && t->children.size() == 2
        && t->children[1] && t->children[1]->kind == NodeKind::QualifiedName
        && t->children[1]->children.size() == 2
        && t->children[1]->children[0] && t->children[1]->children[1]
        && t->children[1]->children[0]->kind == NodeKind::NameRef
        && t->children[1]->children[1]->kind == NodeKind::NameRef
        && !t->children[1]->children[1]->resolved_decl) {
        const Node& bound = *t->children[1];
        const Declaration* q = bound.children[0]->resolved_decl;
        const Scope* qs = q && q->kind == DeclKind::Type && !q->is_template
                && q->ast_node && q->ast_node->kind == NodeKind::ClassDecl
            ? class_scope_of(*q) : nullptr;
        const auto* hit = qs ? qs->find_direct(bound.children[1]->text)
                             : nullptr;
        const Declaration* var = hit && hit->size() == 1 ? hit->front()
                                                         : nullptr;
        if (var && var->kind == DeclKind::Variable
            && var->owning_scope == qs) {
            NodePtr probe = deep_copy(bound);
            probe->children[1]->resolved_decl = var;
            probe->resolved_decl = var;
            if (NodePtr folded = semantics::fold_template_arg(
                    *probe, st.target_info());
                folded && folded->kind == NodeKind::IntegerLit) {
                t->children[1] = std::move(folded);
            }
        }
    }
    // #3150 — `typename T::template tx<long> tp;` read through `D<HL>`
    // is `HL::tx<long>`, a member ALIAS TEMPLATE whose name was never
    // pinned: pin a copy's leaf to the one alias template of that name
    // declared directly in the (non-template) class the qualifier is
    // pinned to, and keep the reduction only when it is complete.
    if (t->kind == NodeKind::TemplateId && t->children.size() >= 2
        && t->children[0] && t->children[0]->kind == NodeKind::QualifiedName
        && t->children[0]->children.size() == 2) {
        const Node& qn = *t->children[0];
        const Node* qual = qn.children[0].get();
        const Node* name = qn.children[1].get();
        const Declaration* q = qual && qual->kind == NodeKind::NameRef
            ? qual->resolved_decl : nullptr;
        const Scope* qs = q && q->kind == DeclKind::Type && !q->is_template
                && q->ast_node && q->ast_node->kind == NodeKind::ClassDecl
            ? class_scope_of(*q) : nullptr;
        const auto* hit = qs && name && name->kind == NodeKind::NameRef
                && !name->resolved_decl
            ? qs->find_direct(name->text) : nullptr;
        const Declaration* alias = hit && hit->size() == 1
            ? hit->front() : nullptr;
        if (alias && alias->is_template && alias->owning_scope == qs
            && alias->ast_node
            && ast_helpers::alias_target_of(*alias->ast_node)) {
            NodePtr probe = deep_copy(*t);
            probe->children[0]->children[1]->resolved_decl = alias;
            probe->children[0]->resolved_decl = alias;
            NodePtr r = try_reduce_alias_template_id(*probe, st);
            if (r && tree_is_fully_reduced(*r, &st)) return r;
        }
    }
    for (auto& c : t->children) c = reduce_substituted_member_type(std::move(c), st);
    return t;
}

// Wave d13 residue — inside a class template the bare template name is
// its injected-class-name ([temp.local]/1): `Node* next;` declares a
// `Node<T>*`. Substituted, that name is still the bare `Node`, which is
// no type outside the class; spell it as the template-id of the head's
// arguments (`Node<int>*`). Only for the PRIMARY (`cls` itself is the
// pin — a partial specialisation's injected name is its own pattern,
// left alone) and only when every parameter is bound, not a pack;
// otherwise the type is returned as it was and the caller declines.
NodePtr spell_injected_class_name(NodePtr t, const Declaration& cls,
                                  const SubstitutionMap& mapping) {
    if (!t || !cls.is_template || !cls.template_decl_node) return t;
    // The kind of the parameter a template-id's `i`th argument binds:
    // an injected-class-name given to a TEMPLATE template parameter
    // names the template itself ([temp.local]/1 — `Other<Node>` stays
    // `Other<Node>`). Unknown when the template-id's template is not
    // pinned, which declines the whole rewrite.
    auto param_kind_at = [](const Node& tid, std::size_t i)
        -> std::optional<NodeKind> {
        if (tid.children.empty() || !tid.children[0]) return std::nullopt;
        const Node& head = *tid.children[0];
        const Declaration* d = head.resolved_decl;
        if (!d && head.kind == NodeKind::QualifiedName
            && !head.children.empty() && head.children.back()) {
            d = head.children.back()->resolved_decl;
        }
        const Node* td = d ? d->template_decl_node.get() : nullptr;
        if (!td || td->children.empty() || !td->children[0]
            || td->children[0]->kind != NodeKind::TemplateParamList
            || td->children[0]->children.empty()) {
            return std::nullopt;
        }
        const auto& ps = td->children[0]->children;
        const Node* p = i < ps.size() ? ps[i].get() : nullptr;
        if (!p && ps.back() && ps.back()->is_pack) p = ps.back().get();
        if (!p) return std::nullopt;
        return p->kind;
    };
    std::function<bool(NodePtr&)> walk = [&](NodePtr& n) -> bool {
        if (!n) return true;
        if (n->kind == NodeKind::NameRef && n->resolved_decl == &cls) {
            const Node& td = *cls.template_decl_node;
            if (td.children.empty() || !td.children[0]
                || td.children[0]->kind != NodeKind::TemplateParamList) {
                return false;
            }
            auto tid = std::make_unique<Node>();
            tid->kind = NodeKind::TemplateId;
            tid->start_loc = n->start_loc;
            tid->end_loc = n->end_loc;
            auto list = std::make_unique<Node>();
            list->kind = NodeKind::TemplateArgList;
            for (const auto& p : td.children[0]->children) {
                if (!p || p->is_pack) return false;
                const std::string_view pn = ast_helpers::template_param_name(*p);
                auto it = pn.empty() ? mapping.end() : mapping.find(pn);
                if (it == mapping.end() || !it->second) return false;
                list->children.push_back(deep_copy(*it->second));
            }
            tid->children.push_back(std::move(n));
            tid->children.push_back(std::move(list));
            n = std::move(tid);
            return true;
        }
        if (n->kind == NodeKind::TemplateId) {
            // The head is a template's name, never rewritten; an
            // argument naming the class is rewritten only for a
            // parameter that takes a type or a value.
            for (std::size_t i = 1; i < n->children.size(); ++i) {
                NodePtr& c = n->children[i];
                if (!c || c->kind != NodeKind::TemplateArgList) {
                    if (!walk(c)) return false;
                    continue;
                }
                for (std::size_t j = 0; j < c->children.size(); ++j) {
                    NodePtr& a = c->children[j];
                    if (a && a->kind == NodeKind::NameRef
                        && a->resolved_decl == &cls) {
                        const auto k = param_kind_at(*n, j);
                        if (!k) return false;
                        if (*k == NodeKind::TemplateTemplateParam) continue;
                    }
                    if (!walk(a)) return false;
                }
            }
            return true;
        }
        for (auto& c : n->children) {
            if (!walk(c)) return false;
        }
        return true;
    };
    NodePtr copy = deep_copy(*t);
    if (!walk(copy)) return t;
    return copy;
}

void fold_member_decltypes_through_mapping(
        NodePtr& slot, const Declaration& cls, const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping, SymbolTable& st) {
    if (!slot) return;
    Node& n = *slot;
    if (n.kind == NodeKind::DecltypeExpr && n.children.size() == 1
        && n.children[0] && n.children[0]->kind == NodeKind::NameRef
        && !is_global_qualified_name(*n.children[0])) {
        const Scope* cs = class_scope_of(cls);
        const auto* hit = cs ? cs->find_direct(n.children[0]->text) : nullptr;
        if (hit && hit->size() == 1 && hit->front()
            && hit->front()->kind == DeclKind::Variable
            && hit->front()->owning_scope == cs) {
            Node probe;
            probe.kind = NodeKind::DecltypeExpr;
            probe.start_loc = n.start_loc;
            probe.end_loc = n.end_loc;
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::NameRef;
            ref->text = n.children[0]->text;
            ref->start_loc = n.children[0]->start_loc;
            ref->end_loc = n.children[0]->end_loc;
            ref->resolved_decl = hit->front();
            probe.children.push_back(std::move(ref));
            NodePtr declared = infer_decltype_type(probe, st, cs);
            if (declared && !type_contains_auto_placeholder(*declared)) {
                SubstitutionResult sub = substitute(*declared, mapping,
                                                    pack_mapping,
                                                    st.target_info());
                if (sub.ok) {
                    sub.tree = reduce_substituted_member_type(
                        spell_injected_class_name(std::move(sub.tree), cls,
                                                  mapping),
                        st);
                }
                std::string spelled;
                if (sub.ok && sub.tree && !has_dependent(*sub.tree)
                    && names_only_outside_class(*sub.tree, cs)
                    && canonical::spell(*sub.tree, spelled, st.target_info())
                    && !spelled.empty()) {
                    sub.tree->start_loc = n.start_loc;
                    sub.tree->end_loc = n.end_loc;
                    slot = std::move(sub.tree);
                    return;
                }
            }
        }
    }
    // Wave d13 residue — `decltype(f())` for a member function `f` of
    // the class (`template<class T> struct F { static T f(); using A =
    // decltype(f()); };`): a call's type is the function's declared
    // return type ([expr.call]/14, [dcl.type.decltype]/1.5), written in
    // the class's parameters like a data member's, so `F<long>::A` is
    // that return type substituted. Only for the class's ONE function of
    // that name (no overload to resolve, no template to deduce) whose
    // return type is written out: neither a placeholder, nor
    // cv-qualified at the top (a non-class prvalue drops it,
    // [expr.type]/2); and the substituted answer must be concrete,
    // spellable and name nothing the class declares.
    // Parentheses around a call change nothing (`decltype((f()))`: only
    // an id-expression or a member access is read unparenthesized).
    const Node* call = n.kind == NodeKind::DecltypeExpr
            && n.children.size() == 1 ? n.children[0].get() : nullptr;
    while (call && call->kind == NodeKind::ParenExpr
           && call->children.size() == 1) {
        call = call->children[0].get();
    }
    if (call && call->kind == NodeKind::CallExpr
        && !call->children.empty() && call->children[0]
        && call->children[0]->kind == NodeKind::NameRef
        && !is_global_qualified_name(*call->children[0])) {
        const Scope* cs = class_scope_of(cls);
        const auto* hit =
            cs ? cs->find_direct(call->children[0]->text) : nullptr;
        const Declaration* fd = hit && hit->size() == 1 ? hit->front()
                                                        : nullptr;
        const Node* fn = fd && fd->kind == DeclKind::Function
                && fd->owning_scope == cs && !fd->is_template
                && !fd->template_decl_node ? fd->ast_node.get() : nullptr;
        if (fn && fn->kind == NodeKind::DeclModifierList
            && !fn->children.empty()) {
            fn = fn->children.back().get();
        }
        const Node* ret = fn
                && (fn->kind == NodeKind::FuncDecl
                    || fn->kind == NodeKind::FuncDef)
                && !fn->children.empty() ? fn->children[0].get() : nullptr;
        if (ret && !type_contains_auto_placeholder(*ret)) {
            SubstitutionResult sub = substitute(*ret, mapping, pack_mapping,
                                                st.target_info());
            if (sub.ok) {
                sub.tree = reduce_substituted_member_type(
                    spell_injected_class_name(std::move(sub.tree), cls,
                                              mapping),
                    st);
            }
            // #3150 — `static const T f()`: the call is a prvalue, and
            // a prvalue of a cv-qualified non-class type has the
            // unqualified type ([expr.type]/2), so `CV<long>::A` is
            // `long`. Dropped only over a substituted builtin or
            // pointer; any other cv-qualified answer (a class, which
            // keeps it, an enumeration, an alias) still declines below.
            if (sub.ok && sub.tree
                && sub.tree->kind == NodeKind::QualifiedType) {
                const Node* core = sub.tree.get();
                while (core && core->kind == NodeKind::QualifiedType
                       && core->children.size() == 1
                       && (core->keyword_id == KeywordId::Const
                           || core->keyword_id == KeywordId::Volatile)) {
                    core = core->children[0].get();
                }
                if (core && (core->kind == NodeKind::BuiltinType
                             || core->kind == NodeKind::PointerType)) {
                    while (sub.tree->kind == NodeKind::QualifiedType) {
                        NodePtr inner = std::move(sub.tree->children[0]);
                        sub.tree = std::move(inner);
                    }
                }
            }
            std::string spelled;
            if (sub.ok && sub.tree && !has_dependent(*sub.tree)
                && sub.tree->kind != NodeKind::QualifiedType
                && names_only_outside_class(*sub.tree, cs)
                && canonical::spell(*sub.tree, spelled, st.target_info())
                && !spelled.empty()) {
                sub.tree->start_loc = n.start_loc;
                sub.tree->end_loc = n.end_loc;
                slot = std::move(sub.tree);
                return;
            }
        }
    }
    for (auto& c : n.children) {
        fold_member_decltypes_through_mapping(c, cls, mapping, pack_mapping,
                                              st);
    }
}

// c6f1p-k2 — the target is carried OUT of the class: it is
// spliced where `Head::member` was written (a default template
// argument, a key, a use site), so every name in it that the
// class's own scope bound must still mean that entity there. Three
// steps: (1) copy — a plain class's target is concrete as written,
// so it is COPIED with its pins (`substitute`'s [E1] policy would
// drop a Function's), a template's is substituted with the head's
// mapping as before; (2) every `decltype` the class's own scope
// can answer becomes that type (`fold_decltypes_in_class_scope`);
// (3) every remaining name the class declares is qualified by the
// head (`rehome_class_member_names`), judged against the names the
// class's WRITTEN target spells (`own_names`) so that a spliced-in
// argument is never taken for a member. A target that cannot be
// carried declines the whole reduction (the pre-c6f1p key).
static SubstitutionResult carry_out_of_class(const Node& t, const Node& qname,
                                             const Declaration& body_decl, bool plain_body,
                                             const SubstitutionMap& mapping,
                                             const SubstitutionPackMap& pack_mapping,
                                             SymbolTable& st) {
    SubstitutionResult r;
    if (plain_body) {
        r.tree = deep_copy(t);
    } else {
        r = substitute(t, mapping, pack_mapping, st.target_info());
        if (!r.ok || !r.tree) return r;
        fold_member_decltypes_through_mapping(r.tree, body_decl,
                                              mapping, pack_mapping, st);
        type_member_expressions(r.tree, qname, body_decl, mapping, pack_mapping, st);
    }
    fold_decltypes_in_class_scope(r.tree, st,
                                  class_scope_of(body_decl));
    std::unordered_set<std::string_view> own_names;
    std::function<void(const Node&)> names = [&](const Node& x) {
        if (x.kind == NodeKind::NameRef && !x.text.empty()) {
            own_names.insert(x.text);
        }
        for (const auto& ch : x.children) {
            if (ch) names(*ch);
        }
    };
    names(t);
    if (!rehome_class_member_names(r.tree, qname, body_decl,
                                   own_names, st)) {
        r.ok = false;
        r.tree.reset();
    }
    return r;
}

}  // namespace

// `decltype` nodes of a type: one written there, and (`through_aliases`) any
// alias-template id, whose type-id may be one.
bool holds_decltype(const Node& n, bool through_aliases) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    if (through_aliases && n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        const Node& head = *n.children[0];
        const Declaration* d = head.resolved_decl;
        if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
            d = head.children.back()->resolved_decl;
        if (d && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl) return true;
    }
    for (const auto& c : n.children)
        if (c && holds_decltype(*c, through_aliases)) return true;
    return false;
}

// Every `decltype` of the target of a member alias, `slot`, whose operand reads a
// member of the class `cls` or of a class around it: `m`, `(m)`, `&m`, `*m`, `m.x` or
// a call `f(...)` of its only function `f`. The type is written in the class that
// declares the member and carried out of that class, as an alias there would be.
// Any other operand stays. `qname` names `cls` with `mapping`: `Al<int>::N::s`.
void type_member_expressions(NodePtr& slot, const Node& qname, const Declaration& cls,
                             const SubstitutionMap& mapping,
                             const SubstitutionPackMap& pack_mapping, SymbolTable& st) {
    if (!slot) return;
    if (slot->kind != NodeKind::DecltypeExpr || slot->children.size() != 1 || !slot->children[0]) {
        for (auto& c : slot->children)
            type_member_expressions(c, qname, cls, mapping, pack_mapping, st);
        return;
    }
    NodePtr probe = deep_copy(*slot);
    // The member the operand begins with.
    Node* first = probe->children[0].get();
    bool address = false;
    const Node* call = nullptr;
    while (first) {
        const bool takes_address = first->kind == NodeKind::UnaryOp && !address && !call
            && (first->punct_id == PunctuatorId::Amp || first->punct_id == PunctuatorId::Star);
        const bool calls = first->kind == NodeKind::CallExpr && !call && !address;
        const bool reads_member = first->kind == NodeKind::MemberAccess
            && first->punct_id == PunctuatorId::Dot && !call;
        if ((!takes_address && !calls && !reads_member && first->kind != NodeKind::ParenExpr)
            || first->children.empty()) break;
        address = address || takes_address;
        if (calls) call = first;
        first = first->children[0].get();
    }
    // `Al::m` is `m` of `Al`.
    std::string_view of;
    if (first && first->kind == NodeKind::QualifiedName && !first->is_global_qualified && !address
        && first->children.size() == 2 && first->children[0]->kind == NodeKind::NameRef
        && first->children[1]->kind == NodeKind::NameRef) {
        of = first->children[0]->text;
        first->text = first->children[1]->text;
        first->kind = NodeKind::NameRef;
        first->resolved_decl = nullptr;
        first->children.clear();
    }
    if (!first || first->kind != NodeKind::NameRef || is_global_qualified_name(*first)) return;
    // The class that declares it, `out` classes out of `cls`.
    const Declaration* in = &cls;
    const Declaration* member = nullptr;
    std::size_t out = 0;
    for (; in; ++out) {
        if (!of.empty() && of != template_or_self(*in).name) {
            // `F::z` of a scoped enumeration `F` is an `F`.
            std::vector<const Declaration*> found;
            if (class_declares_member(*in, of, &found) != ClassMember::No) {
                if (found.size() != 1 || !found[0]->ast_node || first != probe->children[0].get()
                    || found[0]->ast_node->kind != NodeKind::EnumDecl) return;
                first->text = of;
                member = found[0];
                break;
            }
            const Scope* const around = class_scope_around(in->owning_scope);
            in = around ? around->owning_decl : nullptr;
            continue;
        }
        std::vector<const Declaration*> found;
        const ClassMember is = class_declares_member(*in, first->text, &found);
        const Scope* const scope = class_scope_of(*in);
        if (is != ClassMember::No) {
            if (is == ClassMember::Yes && found.size() == 1 && found[0]->owning_scope == scope)
                member = found[0];
            break;
        }
        if (uninstantiated_base_with_type(st, in, first->text, nullptr, true)) return;
        const Scope* const around = scope ? class_scope_around(in->owning_scope) : nullptr;
        in = around ? around->owning_decl : nullptr;
    }
    if (!member || out + 2 > qname.children.size()
        || (first->resolved_decl && first->resolved_decl != member)) return;
    first->resolved_decl = member;
    // Its type as the class writes it.
    NodePtr written;
    if (member->kind == DeclKind::Function) {
        const Node* fn = call && !member->is_template && !member->template_decl_node
            ? member->ast_node.get() : nullptr;
        if (fn && fn->kind == NodeKind::DeclModifierList && !fn->children.empty())
            fn = fn->children.back().get();
        if (!fn || (fn->kind != NodeKind::FuncDecl && fn->kind != NodeKind::FuncDef)
            || fn->children.empty() || !fn->children[0]
            || call != ast_helpers::peel_parens(probe->children[0].get())) return;
        written = deep_copy(*fn->children[0]);
    } else if (!of.empty() && member->kind == DeclKind::Type) {
        written = deep_copy(*first);
    } else if (!call && (member->kind == DeclKind::Variable || member->kind == DeclKind::Enumerator)) {
        written = infer_decltype_type(*probe, st, class_scope_of(*in));
    }
    if (!written || type_contains_auto_placeholder(*written)) return;
    NodePtr named = deep_copy(qname);
    named->children.erase(named->children.end() - static_cast<std::ptrdiff_t>(out + 1),
                          named->children.end());
    named->children.push_back(deep_copy(*first));
    SubstitutionResult type = carry_out_of_class(*written, *named, *in, /*plain_body=*/false,
                                                 mapping, pack_mapping, st);
    if (!type.ok || !type.tree || has_dependent(*type.tree)
        || holds_decltype(*type.tree, /*through_aliases=*/false)) return;
    // Nothing in it may still mean a member of the template.
    const Declaration* outermost = &cls;
    while (const Scope* const around = class_scope_around(outermost->owning_scope)) {
        if (!around->owning_decl) return;
        outermost = around->owning_decl;
    }
    const Scope* const inside = class_scope_of(*outermost);
    const std::function<bool(const Node&)> names_member = [&](const Node& n) {
        for (const Scope* s = n.kind == NodeKind::NameRef && n.resolved_decl
                 ? n.resolved_decl->owning_scope : nullptr; s; s = s->parent)
            if (s == inside) return true;
        return std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && names_member(*c); });
    };
    if (names_member(*type.tree)) return;
    // A prvalue of a type that is no class has no `const` ([expr.type]/2).
    if (const Node* const bare = ast_helpers::peel_cv(type.tree.get()); call && bare != type.tree.get()) {
        if (bare->kind != NodeKind::BuiltinType && bare->kind != NodeKind::PointerType) return;
        type.tree = deep_copy(*bare);
    }
    type.tree->start_loc = slot->start_loc;
    type.tree->end_loc = slot->end_loc;
    slot = std::move(type.tree);
}

// #2172 — bumped by every alias-member read whose specialisation pick
// was undecided (SpecMatch::undecided); see
// `try_reduce_alias_template_id_decided`.
long g_undecided_alias_picks = 0;

// `A<4>`, `N::A<4>` or a class `A` itself for the name `A`; an alias has a name that is no member of the class.
// Nobody looked up the `In` of `L<N>::template In<3>`: as the name of a base it can only be the class.
static bool names_the_class(const Node& type, std::string_view name) {
    const Node* last = &type;
    bool qualified = false, with_arguments = false;
    while ((last->kind == NodeKind::QualifiedName || last->kind == NodeKind::TemplateId) && !last->children.empty()) {
        const bool id = last->kind == NodeKind::TemplateId;
        (id ? with_arguments : qualified) = true;
        const Node* const next = id ? last->children.front().get() : last->children.back().get();
        if (!next) return false;
        last = next;
    }
    if (last->kind != NodeKind::NameRef || last->text != name) return false;
    const Declaration* const d = last->resolved_decl;
    return d ? d->kind == DeclKind::Type && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl
             : qualified && with_arguments;
}

namespace {

// `step` is what a member of a class stands for, `typename F<L<T...>, std::conditional_t<C, typename A::template push<H>,
// A>>::type`: the next class gets the list that its argument names. As written, `A` stands in it twice, and the text
// doubles with each element: false for a long one with a `C` that has no value yet.
bool read_arguments_of_step(Node& step, SymbolTable& st) {
    const long guesses = g_undecided_alias_picks;
    const auto read = [&](Node& id) {
        if (id.kind != NodeKind::TemplateId || id.children.size() != 2 || !id.children[1] || !args_are_concrete(id)) return;
        for (NodePtr& a : id.children[1]->children) {
            if (!a || (a->kind != NodeKind::TemplateId && a->kind != NodeKind::QualifiedName)) continue;
            Node one;
            one.kind = NodeKind::TemplateArgList;
            one.children.push_back(std::move(a));
            reduce_template_args_of(one, st);
            a = std::move(one.children[0]);
        }
    };
    read(step);
    if (step.kind == NodeKind::QualifiedName)
        for (auto& c : step.children)
            if (c) read(*c);
    int nodes = kMaxNodesOfUndecidedType;
    return g_undecided_alias_picks == guesses || !has_more_nodes_than(step, nodes);
}

}  // namespace

// c6f1p — the MEMBER half of `Head::member`: find `leaf` among
// `body_class`'s member aliases (or on a base, substituted), substitute
// its target with the head's `mapping`, chase a bare member-alias chain
// and reduce the result again. Shared by the two head shapes
// `try_reduce_qname_member` accepts — a class TEMPLATE-ID (the mapping
// binds the primary's or the selected partial specialization's
// parameters) and a NON-template class NAME (`Clk::dur`; the mapping is
// empty) — so both reduce through the one body walk.
NodePtr reduce_member_in_class_body(const Node& qname, const Node& leaf,
                                    const Declaration* body_decl,
                                    bool plain_body,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st) {
    if (!body_decl || !body_decl->ast_node) return nullptr;
    const Node* body_class = body_decl->ast_node;
    // Find the named member alias in body_class's ClassBody.
    const Node* class_body = nullptr;
    for (const auto& c : body_class->children) {
        if (c && c->kind == NodeKind::ClassBody) {
            class_body = c.get();
            break;
        }
    }
    if (!class_body) return nullptr;
    const std::string_view target_name = leaf.text;
    // The member-alias table of `body_class`, by name. Used twice: for
    // the requested member, and for the alias-to-alias chase below.
    auto find_member_alias =
        [&class_body](std::string_view want) -> const Node* {
        for (const auto& m : class_body->children) {
            if (!m) continue;
            const Node* probe = m.get();
            if (probe->kind == NodeKind::DeclModifierList
                && !probe->children.empty()) {
                probe = probe->children.back().get();
            }
            if (probe && probe->kind == NodeKind::UsingAliasDecl
                && probe->children.size() >= 2
                && probe->children[0]
                && probe->children[0]->kind == NodeKind::NameRef
                && probe->children[0]->text == want) {
                return probe->children[1].get();
            }
            if (probe && probe->kind == NodeKind::TypedefDecl
                && probe->children.size() >= 2
                && probe->children[1]
                && probe->children[1]->kind == NodeKind::NameRef
                && probe->children[1]->text == want) {
                return probe->children[0].get();
            }
        }
        return nullptr;
    };
    const Node* alias_target = find_member_alias(target_name);
    if (!alias_target) {
        // `using H::st;` names the member of that base, whatever the other bases declare.
        for (const auto& m : class_body->children) {
            const Node* const named = m && m->kind == NodeKind::UsingDecl && m->keyword_id != KeywordId::Enum
                && m->children.size() == 1 ? m->children[0].get() : nullptr;
            if (!named || named->kind != NodeKind::QualifiedName || named->children.size() < 2
                || !named->children.back() || named->children.back()->kind != NodeKind::NameRef
                || named->children.back()->text != target_name) continue;
            // `using base::Table;` over `using base = Table<K>;` names the constructors, no member.
            if (semantics::inherits_constructors(*body_decl, *m)) continue;
            SubstitutionResult of_base = carry_out_of_class(*named, qname, *body_decl, plain_body,
                                                            mapping, pack_mapping, st);
            return of_base.ok && of_base.tree ? try_reduce_qname_member(*of_base.tree, st) : nullptr;
        }
        // Inherited member alias — the SFINAE-friendly trait idiom
        // (`struct common_reference<T, U> : __cmnref::two<T, U> {};`)
        // keeps `type` on a BASE. Substitute each base spec with the
        // instance mapping and retry the same reduction against the
        // synthetic `Base<Concrete>::member` shape.
        std::vector<const Node*> bases;
        std::vector<NodePtr> expanded;   // `struct Mx : B... {};`
        for (const auto& m : body_class->children) {
            if (m && m->kind == NodeKind::BaseSpec) bases.push_back(m.get());
            if (!m || m->kind != NodeKind::BaseSpecList) continue;
            const Node* list = m.get();
            if (std::any_of(m->children.begin(), m->children.end(),
                            [](const NodePtr& b) { return b && b->kind == NodeKind::PackExpansion; })) {
                SubstitutionResult all = substitute(*m, mapping, pack_mapping, st.target_info());
                if (!all.ok || !all.tree) return nullptr;
                expanded.push_back(std::move(all.tree));
                list = expanded.back().get();
            }
            for (const auto& b : list->children)
                if (b && b->kind == NodeKind::BaseSpec) bases.push_back(b.get());
        }
        const Scope* const own = class_scope_of(*body_decl);
        const auto* const members = own ? own->find_direct(leaf.text) : nullptr;
        const bool declares_the_name = members && !members->empty();   // `struct A {};` in a class with a base `A<N>`
        NodePtr found;
        for (const Node* m : bases) {
            if (m->children.empty() || !m->children[0]) continue;
            SubstitutionResult bs =
                substitute(*m->children[0], mapping, pack_mapping, st.target_info());
            if (!bs.ok || !bs.tree) continue;
            // `D<4>::B` over `struct D : B<N>` is the injected-class-name of that base ([class.pre]/2): the class `B<4>`.
            if (!declares_the_name && names_the_class(*bs.tree, leaf.text)) {
                if (found && !types_equal(*bs.tree, *found)) return nullptr;
                bs.tree->start_loc = qname.start_loc;
                bs.tree->end_loc = qname.end_loc;
                found = std::move(bs.tree);
                continue;
            }
            if (!read_arguments_of_step(*bs.tree, st)) return nullptr;
            auto qn = std::make_unique<Node>();
            qn->kind = NodeKind::QualifiedName;
            qn->start_loc = qname.start_loc;
            qn->end_loc = qname.end_loc;
            qn->children.push_back(std::move(bs.tree));
            auto lf = std::make_unique<Node>();
            lf->kind = NodeKind::NameRef;
            lf->text = leaf.text;
            lf->start_loc = leaf.start_loc;
            lf->end_loc = leaf.end_loc;
            qn->children.push_back(std::move(lf));
            NodePtr again = try_reduce_qname_member(*qn, st);
            // A class or an enumeration nested in a plain base is `Base::N`.
            const Declaration* base = !again && qn->children[0]->kind == NodeKind::NameRef
                ? qn->children[0]->resolved_decl : nullptr;
            if (base && base->kind == DeclKind::Type && !base->is_template && base->introduced_scope)
                if (const auto* hit = base->introduced_scope->find_direct(leaf.text);
                    hit && hit->size() == 1 && hit->front()->kind == DeclKind::Type
                    && !hit->front()->is_template) {
                    qn->children[1]->resolved_decl = hit->front();
                    again = std::move(qn);
                }
            if (!again && qn && qn->children[0]->kind != NodeKind::NameRef
                && names_type_of_instance(*qn, st)) again = std::move(qn);
            // Two bases with a member of that name: one type or ambiguous.
            if (again && found && !types_equal(*again, *found)) return nullptr;
            if (again) found = std::move(again);
        }
        return found;
    }
    const auto copy_target = [&](const Node& t) {
        return carry_out_of_class(t, qname, *body_decl, plain_body, mapping, pack_mapping, st);
    };
    SubstitutionResult sr = copy_target(*alias_target);
    if (!sr.ok || !sr.tree) return nullptr;
    sr.tree->start_loc = qname.start_loc;
    sr.tree->end_loc = qname.end_loc;
    // #1067 — the substituted target may be a BARE member-alias name of
    // the same class: `vector<T, A>` spells `using iterator = pointer;`
    // over `using pointer = typename allocator_traits<A>::pointer;`, so
    // reducing `vector<int, allocator<int>>::iterator` stopped at the
    // NameRef `pointer` — a name that means nothing outside `vector`'s
    // scope, and which the key speller cannot peel because
    // `substitute`'s CB-75 rule drops the pin to the primary's own
    // class-body alias. The key then read `default_searcher<pointer,
    // …>` and matched only the DECOY instance filed under the same
    // unreduced spelling. Chase the chain here, with the SAME mapping,
    // so the reduction reaches the concrete type it exists to produce.
    // Bounded like every alias walk in this file (a self-naming or
    // cyclic alias simply stops). Where the class has a scope the names of
    // its members are qualified by now, and a bare one came with an argument:
    // `size_type` for `T` in `using value_type = T;` of `Al<size_type>`.
    const bool members_are_qualified = class_scope_of(*body_decl) != nullptr;
    for (int hop = 0; hop < 4 && !members_are_qualified && sr.tree->kind == NodeKind::NameRef; ++hop) {
        const Node* next = find_member_alias(sr.tree->text);
        if (!next) break;
        SubstitutionResult sr2 = copy_target(*next);
        if (!sr2.ok || !sr2.tree) break;
        sr2.tree->start_loc = qname.start_loc;
        sr2.tree->end_loc = qname.end_loc;
        sr = std::move(sr2);
    }
    // Recursive reduction on the result — the alias target might
    // itself be a `typename TID::member` shape (alias-chain).
    reduce_typename_member_aliases(*sr.tree, st);
    if (!read_arguments_of_step(*sr.tree, st)) return nullptr;
    if (NodePtr again = try_reduce_qname_member(*sr.tree, st)) {
        return again;
    }
    // `It<V, is_map ? 2 : 1>` with a static member `is_map` of the class is `It<V, 2>`: outside of the class, in the
    // arguments of a template, nobody folds it, and the class was filed by the name `Map<int>::iterator`.
    if (const InstanceRegistry* const registry = st.instance_registry(); registry && registry->root_ast())
        fold_nttp_args_in_instance_body(*sr.tree, st, registry->root_ast());
    semantics::fold_template_arg_constants(*sr.tree, st);
    // `using s = char[k];` is the type `char[4]`; unknown before `k` is computed.
    if (!semantics::evaluate_array_bounds_in(*sr.tree, st)) ++g_undecided_alias_picks;
    return std::move(sr.tree);
}

}  // namespace instantiate_internal
