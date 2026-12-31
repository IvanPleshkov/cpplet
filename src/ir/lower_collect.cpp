#include "ir/lower_internal.h"
#include "parser/layout_attributes.h"
#include "semantics/ast_layout.h"
#include "ir/callable_select.h"
#include "semantics/aggregate.h"
#include "semantics/ast_helpers.h"
#include "semantics/canonical_name.h"
#include "semantics/derive_comparison_ops.h"
#include "semantics/fold_constants.h"
#include "semantics/intrinsics.h"
#include "semantics/instantiate.h"
#include "semantics/lower_lambdas.h"
#include "semantics/validate_member_access.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <map>
#include <string>
#include <unordered_map>
#include <optional>
#include <unordered_set>

// Phase A/B collection + post-collection setup.
//
// This file groups the methods that build the IR module's class /
// function / global tables from the resolved AST, plus the
// post-body-lowering steps (member init expressions, dtor tails,
// static-assert evaluation) that run AFTER `lower_bodies`.
//
// Roughly the lowering pipeline this file owns:
//
//   collect_classes      — Phase A1 (empty ir::Class per ClassDecl)
//   resolve_class_bases  — Phase A2 (link bases now every class is
//                                     declared)
//   flatten_class_fields — Phase A3 (own + inherited fields)
//   collect_functions    — Phase B (free fns + methods + ctors + dtors)
//   collect_one_function / collect_one_constructor /
//   collect_one_destructor — per-decl Function* materialisation
//   collect_globals      — namespace-scope VarDecls
//   register_cpplet_intrinsic_stubs — synthetic Function*'s for
//                                     `__cpplet_*` builtins and
//                                     `__builtin_unreachable` / `_trap`
//   synthesize_implicit_destructors
//   flatten_class_methods + build_vtables
//
// And the post-`lower_bodies` steps:
//
//   lower_global_initializers
//   lower_member_initializers
//   append_member_destruction_to_dtors (+ helpers)
//   collect_static_asserts

namespace ir {
namespace detail {

static void add_error(Module& module, const DiagnosticLocation& loc, Function* fn, const char* text) {
    Module::UntypedSite s;
    s.line = loc.line;
    s.column = loc.column;
    s.tu_index = loc.tu_index;
    s.fn = fn;
    s.text = text;
    module.deferred_error_sites.push_back(std::move(s));
}

void Lowerer::collect_classes(const Node& n) {
    switch (n.kind) {
        case NodeKind::Root:
        case NodeKind::NamespaceBody:
            for (const auto& c : n.children) {
                if (c) collect_classes(*c);
            }
            return;
        case NodeKind::NamespaceDecl:
            // NamespaceDecl shape: (NameRef?, NamespaceBody) — an
            // anonymous namespace has no name child, so scan by kind
            // instead of assuming the body sits at children[1].
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::NamespaceBody) {
                    collect_classes(*c);
                }
            }
            return;
        case NodeKind::DeclModifierList:
            // Recurse into the wrapped declaration. The wrapped
            // Decl is the last non-TokenKw child.
            if (const Node* w = wrapped_decl(n)) collect_classes(*w);
            return;
        case NodeKind::ClassDecl: {
            if (n.children.empty()) return;
            const Node* name_p = n.children[0].get();
            // Out-of-line definition of a forward-declared nested class
            // (`struct R::Ctx { … };`) — the name slot is a
            // QualifiedName. scope_builder re-points the nested
            // Declaration's `ast_node` at THIS node, and lower_type
            // reaches the ir::Class through `class_ast_to_ir_[ast_node]`,
            // so the body has to be collected under this key or the
            // type resolves to null and every use lowers to a
            // Placeholder (#844). The ir::Class carries the bare last
            // component, matching what an in-class nested definition
            // produces.
            if (name_p && name_p->kind == NodeKind::QualifiedName) {
                name_p = name_p->children.empty()
                           ? nullptr : name_p->children.back().get();
            }
            if (!name_p || name_p->kind != NodeKind::NameRef) {
                // An anonymous union is no class of its own, the classes in it are (#2332).
                if (ast_helpers::is_anonymous_member(n))
                    for (const auto& c : n.children.front()->children)
                        if (c) collect_classes(*c);
                return;
            }
            // c6f5 — a superseded pattern closure is a pattern body:
            // like a primary under its TemplateDecl it gets no
            // ir::Class, so no member of it is collected or lowered.
            if (is_superseded_pattern_closure(n)) return;
            // #1499 — a body-less ClassDecl (`struct X;`) is a
            // DECLARATION of the class whose Declaration scope_builder
            // coalesced every redeclaration onto: one Declaration and
            // one class scope per entity, and `Declaration::ast_node`
            // re-pointed at the DEFINITION (or kept at the first
            // forward declaration when there is none). The ir::Class
            // is that entity's, so it is minted for the node the
            // Declaration names and never for another redeclaration —
            // a forward declaration used to get its own inert
            // ir::Class even single-TU, and under `--program` a
            // `class X;` in one TU beside a `struct X;` in another
            // (which the merger keeps, spelled apart) made two more.
            // Every consumer that reaches a class through its
            // Declaration already lands on `ast_node`'s class. A node
            // with no class scope (an instance subtree whose nested
            // forward declaration got none) keeps the old shape.
            bool has_body = false;
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::ClassBody) { has_body = true; break; }
            }
            if (!has_body) {
                const Scope* own = st_.scope_for(&n);
                const Declaration* d = own ? own->owning_decl : nullptr;
                if (d && d->ast_node && d->ast_node != &n
                    && d->ast_node->kind == NodeKind::ClassDecl) {
                    return;
                }
            }
            const Node& name_n = *name_p;
            // #2960 — ONE ir::Class per ClassDecl node. The late drain
            // (lower_class_init.cpp, a constructor template instantiated
            // while lowering) re-walks EVERY function-template instance
            // tree for the closures it may have synthesized, and so
            // reached a class LOCAL to an instance (`f<int>()::Cand`) a
            // second time: a second ir::Class of the same name replaced
            // the first in `class_ast_to_ir_`, so code lowered before
            // the drain and code lowered after it named two classes,
            // and copying one into the other was "no viable conversion
            // from 'f<int>()::Cand' to 'f<int>()::Cand'". A node already
            // collected keeps its class; its children are still walked,
            // for a nested or synthesized class added since.
            const bool collected = class_ast_to_ir_.count(NodeKey{&n}) != 0;
            if (!collected) {
                auto cls = std::make_unique<Class>();
                cls->name = name_n.text;
                cls->leaf = name_n.text;   // #1037 — the spelled name, kept
                cls->start_loc = n.start_loc;
                cls->ast_back = &n;
                class_ast_to_ir_[NodeKey{&n}] = cls.get();
                module_->classes.push_back(std::move(cls));
            }
            // Recurse into the body to pick up nested classes.
            // Without this, `Outer::Inner` lookup at lower-type time
            // finds the Declaration but no matching ir::Class, and
            // `Inner p;` falls through to placeholder.
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::ClassBody) {
                    for (const auto& bc : c->children) {
                        if (bc) collect_classes(*bc);
                    }
                }
            }
            // #870 — a per-instance lambda closure synthesized by
            // `synthesize_pack_capture_closures` is appended as a
            // TRAILING child of the instance tree it was found in,
            // i.e. a direct ClassDecl child of THIS ClassDecl,
            // OUTSIDE the ClassBody. (Its Scope is parented at
            // `st.root()`, so it is a global-scope class that merely
            // happens to be stored here.) Nothing else ever puts a
            // ClassDecl directly under a ClassDecl — a source-level
            // nested class is a ClassBody child and was collected by
            // the loop above — so this walk adds the synth closures
            // and nothing else. Without it, a capturing lambda in a
            // member of a CLASS TEMPLATE produced a closure class
            // that no collector ever saw and every use of it lowered
            // to `Placeholder "lambda: closure IR not built"`.
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::ClassDecl) {
                    collect_classes(*c);
                }
            }
            return;
        }
        case NodeKind::FuncDef: {
            // Recurse into the body so post-instantiation synth
            // classes (e.g. per-instance pack-capture closures
            // dropped into the function body by
            // `synthesize_pack_capture_closures`) get collected
            // alongside source-level ones.
            //
            // #1390 — walk EVERY child, not just the last one, the
            // way the CtorDef / DtorDef arm below already does.
            // `synthesize_pack_capture_closures` appends the
            // per-instance closure ClassDecl as a TRAILING child of
            // the instance tree it was found in, so for a FuncDef
            // instance `children.back()` is that ClassDecl and the
            // BODY was never walked: every class LOCAL to a function
            // template silently lost its `ir::Class` as soon as any
            // lambda in that instance got a per-instance closure
            // (`L x;` lowered to `(Local x ?)` and `x.k` to
            // `Placeholder "member-access on non-class type:
            // <untyped>.k"`). The switch's `default` arm drops every
            // child kind that is not a Block / ClassDecl / definition
            // node, so widening the walk adds the trailing ClassDecl
            // and nothing else.
            for (const auto& c : n.children) {
                if (c) collect_classes(*c);
            }
            return;
        }
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
        case NodeKind::OutOfLineDtorDef: {
            // CB-189(c) — templated-ctor instances also get
            // per-instance closure ClassDecls dropped into their
            // children by `synthesize_pack_capture_closures`. Walk
            // all children so any trailing synth ClassDecl is
            // collected. Body (Block) child is also walked; its
            // nested ClassDecls (rare) come along the same path.
            // #1292 — a DtorDef body can hold a local class too, and
            // it reaches this walk the same way.
            for (const auto& c : n.children) {
                if (c) collect_classes(*c);
            }
            return;
        }
        // #1292 — a local class defined inside a nested STATEMENT
        // (`if (…) { struct G { … }; … }`, a loop body, a try block)
        // is as much a local class as one in the function's top
        // Block. Walking every child of these statement nodes is
        // safe: the switch's `default` drops everything that is not
        // a Block / ClassDecl / definition node, so only the nested
        // bodies actually recurse.
        case NodeKind::IfStmt:
        case NodeKind::WhileStmt:
        case NodeKind::ForStmt:
        case NodeKind::RangeForStmt:
        case NodeKind::TemplateForStmt:
        case NodeKind::DoStmt:
        case NodeKind::SwitchStmt:
        case NodeKind::LabelStmt:
        case NodeKind::TryStmt:
        case NodeKind::CatchClause:
        case NodeKind::Block: {
            for (const auto& c : n.children) {
                if (c) collect_classes(*c);
            }
            return;
        }
        default:
            return;
    }
}

// Does the class name `name` carry an owner (`Outer<int>::Box<int*>`)?
// A `::` inside the arguments is the argument's.
static bool is_owner_qualified(std::string_view name) {
    int depth = 0;
    for (std::size_t i = 0; i + 1 < name.size(); ++i) {
        const char c = name[i];
        if (c == '<' || c == '(' || c == '[' || c == '{') {
            ++depth;
        } else if (c == '>' || c == ')' || c == ']' || c == '}') {
            --depth;
        } else if (depth == 0 && c == ':' && name[i + 1] == ':') {
            return true;
        }
    }
    return false;
}

// `O<S>::H::G<int>` is filed in the scope of the instance `O<S>`, not of
// its member `H`: the names between them, `H::`.
static std::string plain_owners_within_instance(const Declaration& d) {
    const Scope* instance = d.owning_scope;
    if (!d.specialization_of || !instance || !instance->owning_decl) return {};
    const Declaration* outer = instance->owning_decl->specialization_of;
    std::string out;
    for (const Scope* s = d.specialization_of->owning_scope; outer && s;
         s = s->parent) {
        const Declaration* owner =
            s->kind == ScopeKind::Class ? s->owning_decl : nullptr;
        if (!owner) {
            if (s->kind == ScopeKind::TemplateParams) continue;
            break;
        }
        if (owner == outer || owner == instance->owning_decl) return out;
        if (owner->name.empty() || owner->template_decl_node) break;
        out.insert(0, "::");
        out.insert(0, std::string(owner->name));
    }
    return {};
}

// #1037 (A6 of #1049) — see the comment on the declaration in
// lower_internal.h. One walk over `st_.all_decls()` builds the
// ClassDecl-node -> Declaration side of the same key
// `stamp_aggregate_verdicts` uses (`Declaration::ast_node`, which is
// what `collect_classes` registered in `class_ast_to_ir_`), then every
// newly collected class takes the shared owner prefix.
void Lowerer::qualify_class_names(std::size_t from) {
    if (from >= module_->classes.size()) return;
    std::unordered_map<const Node*, const Declaration*> decl_of;
    for (const auto& d : st_.all_decls()) {
        if (!d || d->kind != DeclKind::Type || !d->ast_node) continue;
        if (d->ast_node->kind != NodeKind::ClassDecl) continue;
        decl_of.emplace(d->ast_node, d.get());
    }
    for (std::size_t i = from; i < module_->classes.size(); ++i) {
        Class* cls = module_->classes[i].get();
        if (!cls || !cls->ast_back || cls->name.empty()) continue;
        const Declaration* d = nullptr;
        auto it = decl_of.find(cls->ast_back);
        if (it != decl_of.end()) {
            d = it->second;
        } else if (const Scope* own = st_.scope_for(cls->ast_back)) {
            // A FORWARD declaration (`struct Ctx;` inside `struct W`,
            // later defined out of line as `struct W::Ctx { … }`) gets
            // its own `ir::Class`, but scope_builder re-points the one
            // Declaration at the DEFINITION's node, so the forward node
            // is in no `Declaration::ast_node`. Its scope still knows
            // the Declaration, and leaving it bare would keep exactly
            // the collision this step removes.
            d = own->owning_decl;
        }
        if (!d) continue;                    // synth closure, no Declaration
        // A template INSTANCE keeps the name it already has: that name
        // IS the key the InstanceRegistry filed it under (the
        // instantiator writes it into the substituted ClassDecl), and
        // every by-name class lookup in lower_type.cpp probes with a
        // freshly spelled registry key. Re-qualifying it here would
        // move one side of that comparison only. `<` in the name is
        // how `spell_owner_class_prefix` itself recognises an instance
        // (canonical_name.cpp:109), and a name that already carries a
        // `::` (`Outer::Inner<args>` / `B::X<int>`, the shapes an
        // instance in a class or a #357 per-namespace instance is
        // filed under) is likewise left alone — the qualification is
        // already there. `Class::leaf` therefore always holds the
        // string the ClassDecl spelled, prefix or no prefix.
        // #1175 round 2 — the ONE case where an instance's own name is
        // NOT already the registry key: a class template nested in a
        // class-template INSTANCE. `materialize_one` files it under
        // `Outer<int>::Box<int*>` (CB-214 threads `outer_class_inst`)
        // but rewrites the substituted ClassDecl's name slot to the
        // BARE `Box<int*>`, because that is the spelling a
        // scope-relative lookup through the outer instance's grafted
        // scope asks for. So `Outer<int>::Box<int*>` and
        // `Outer<char>::Box<int*>` — two instances, two Declarations,
        // two scopes — produced TWO IR classes with ONE name, and
        // every by-name class lookup landed on whichever was collected
        // first: the second outer silently ran the first's body
        // (#1175), and the same collision made a two-owner
        // `Outer::Box` / `Other::Box` TU trap (#1176). Re-qualifying
        // here puts the IR name back on the key. NOT through
        // `spell_owner_class_prefix`: that helper deliberately REFUSES
        // a materialised instance as owner (the self-nesting guard —
        // routing this through it moves 66 of 1520 captures worse,
        // measured in A9d), while a key-head owner must be spelled by
        // its own name. Same walk, same spelling as the key site.
        // An argument's own `::` (`M<char, ns::Z>`) is no owner: the two
        // `M<char, ns::Z>` of `Outer<int>` and `Outer<char>` were one class.
        if (!is_owner_qualified(cls->name)
            && cls->name.find('<') != std::string_view::npos) {
            std::string inst_prefix;
            for (const Scope* sc = d->owning_scope;
                 sc && sc->kind == ScopeKind::Class; ) {
                const Declaration* owner = sc->owning_decl;
                if (!owner || owner->name.empty()
                    || !owner->is_specialization
                    || owner->name.find('<') == std::string::npos) {
                    break;
                }
                inst_prefix.insert(0, "::");
                inst_prefix.insert(0, std::string(owner->name));
                sc = owner->owning_scope;
            }
            if (!inst_prefix.empty()) {
                inst_prefix += plain_owners_within_instance(*d);
                inst_prefix.append(cls->name.data(), cls->name.size());
                cls->name = st_.intern(inst_prefix);
                continue;
            }
        }
        if (cls->name.find('<') != std::string_view::npos) continue;
        if (cls->name.find("::") != std::string_view::npos) continue;
        std::string prefix;
        const bool have_owner =
            canonical::spell_owner_class_prefix(*d, prefix,
                                                /*with_namespace=*/true);
        // #1367 — a FUNCTION-LOCAL class has an owner too, and it is
        // its FUNCTION: two `struct S`, one at namespace scope and one
        // inside `f()`, both stayed `(Class S)`, one IR name for two
        // types (`type_info::name` cannot tell them apart, #1167, and
        // every by-name probe over `module_->classes` lands on
        // whichever was collected first). The 50-line walk that used
        // to live here — `f()::S`, with the function's own enclosing
        // classes ahead of it (`Owner::m()::S`) and the instance
        // spelling for a function template (`f<char>()::S`) — is now
        // inside `spell_owner_class_prefix` itself (#1459 item 2),
        // because a function-local class DOES reach a registry key as
        // a template ARGUMENT and the IR name and the key have to be
        // one answer: with the walk only here, `commit<Match>` was
        // filed once for a global `Match` and a `main()`-local one.
        // `Class::leaf` still keeps the bare `S` for the source-text
        // consumers (A6's split).
        if (!have_owner) continue;
        if (prefix.empty()) continue;
        prefix.append(cls->name.data(), cls->name.size());
        cls->name = st_.intern(prefix);
    }
}

void Lowerer::stamp_aggregate_verdicts() {
    // The key both sides share is `Declaration::ast_node`: it is what
    // `collect_classes` registered in `class_ast_to_ir_` (including
    // instance trees, whose Declarations the symbol table also owns).
    // A Declaration whose ast_node no ir::Class was collected under
    // (functions, variables, forward decls without bodies collected
    // elsewhere) simply misses the map; a Class no Declaration points
    // at (synth closures) keeps verdict 0 = unknown, which every
    // consumer must treat as "keep the conservative path".
    for (const auto& d : st_.all_decls()) {
        if (!d || d->kind != DeclKind::Type || !d->ast_node) continue;
        if (d->ast_node->kind != NodeKind::ClassDecl) continue;
        auto it = class_ast_to_ir_.find(NodeKey{d->ast_node});
        if (it == class_ast_to_ir_.end()) continue;
        // An instance has a second Declaration with this node, its injected-class-name,
        // which has no bases: `DV` of `DV<int>` would answer for a class without the
        // virtual functions and the constructors `DV<int>` has from its base.
        const Scope* const own = st_.scope_for(d->ast_node);
        if (own && own->owning_decl && own->owning_decl != d.get()
            && own->owning_decl->ast_node == d->ast_node)
            continue;
        it->second->aggregate_verdict = static_cast<signed char>(
            semantics::classify_aggregate(d.get()));
        // #785 / #2300 T4 review B1 — the declaration facts the ABI's
        // tail-padding rule (POD for the purpose of layout) reads.
        it->second->decl_facts = semantics::class_decl_facts(d.get(), st_);
    }
}

void Lowerer::resolve_class_bases() {
    for (const auto& cls : module_->classes) {
        if (!cls) continue;
        // #2485 (#2300 T7d-4) — once per class. This pass runs again for every
        // late batch of class trees (the drain in lower_class_init.cpp)
        // and walks every class each time; `resolve_one_base` appends, so
        // an already linked class got each base a second time: `struct
        // D : B` with `bases == {B, B}` and one base slot, which has no
        // layout (a host cell until T7d-4, a refusal after it).
        if (!bases_resolved_.insert(cls.get()).second) continue;
        const Node& cd = *cls->ast_back;
        // Anchor `current_scope_` at the class's own scope for the
        // duration of its base resolution. `resolve_class_decl`
        // walks the scope CHAIN from `current_scope_`, so leaving it
        // at whatever the previous class left behind (or at the
        // root) makes an unqualified base name that lives in an
        // enclosing NAMESPACE unresolvable: `namespace n { class E{};
        // class R : public E {}; }` recorded a null base, and the
        // derived class silently lost every inherited field, method
        // and — the visible symptom — its is-base-of edge, so
        // `catch (const E&)` never matched a thrown `R`. The whole
        // std exception hierarchy was flat for the same reason (#568).
        Scope* saved_scope = current_scope_;
        if (Scope* cs = st_.scope_for(&cd)) current_scope_ = cs;
        for (const auto& child : cd.children) {
            if (!child) continue;
            if (child->kind == NodeKind::BaseSpec) {
                resolve_one_base(*cls, *child);
            } else if (child->kind == NodeKind::BaseSpecList) {
                for (const auto& bs : child->children) {
                    if (bs && bs->kind == NodeKind::BaseSpec) {
                        resolve_one_base(*cls, *bs);
                    }
                }
            }
        }
        current_scope_ = saved_scope;
    }
}

void Lowerer::resolve_one_base(Class& cls, const Node& base_spec) {
    if (base_spec.children.empty()) return;
    const Node& name = *base_spec.children[0];
    const bool is_virtual = base_spec.int_value != 0;
    Class* base = nullptr;
    const Declaration* d = resolve_class_decl(name);
    if (d && d->ast_node) {
        auto it = class_ast_to_ir_.find(NodeKey{d->ast_node});
        if (it != class_ast_to_ir_.end()) base = it->second;
        // Base named through a type alias (`using B = Base; struct
        // D : B {};`): `resolve_class_decl` hands back the ALIAS
        // Declaration (CB-205 prefers a pinned alias over the
        // scope-chain walk), whose `ast_node` is the UsingAliasDecl
        // / TypedefDecl — never a key in `class_ast_to_ir_`. The
        // lookup above missed and the base was recorded as null, so
        // the derived class got no base subobject and lost every
        // inherited field and method, with no diagnostic. Peel the
        // alias by lowering the base name
        // as a type; `lower_type` chases the alias chain to the
        // underlying class. #428.
        if (!base
            && (d->ast_node->kind == NodeKind::UsingAliasDecl
                || d->ast_node->kind == NodeKind::TypedefDecl)) {
            TypePtr bt = lower_type(name);
            if (bt && bt->kind == TypeKind::Struct) base = bt->class_def;
        }
    }
    // #580 — the same alias peel for a base spelled through a
    // QUALIFIED name (`namespace ns { struct P{}; using PA = P; }
    // struct D : ns::PA {};`). The QualifiedName arm of
    // `resolve_class_decl` runs its lookup hits through
    // `pick_best_class`, which keeps only Type Decls whose
    // `ast_node` is a ClassDecl — an alias hit is dropped and `d`
    // comes back NULL, so the unqualified peel above (guarded on
    // `d->ast_node`) never fires. The base was recorded null and
    // the derived class silently lost its whole base subobject:
    // every inherited member lowered to a Placeholder. `lower_type`
    // chases the qualifier path and the alias chain both, so it
    // lands on the underlying class here exactly as it does for the
    // unqualified spelling.
    if (!base && name.kind == NodeKind::QualifiedName) {
        TypePtr bt = lower_type(name);
        if (bt && bt->kind == TypeKind::Struct) base = bt->class_def;
    }
    // #667 — the same peel for a base that arrives as a
    // `decltype(...)` operand. `substitute()` replaces a base-spec
    // template parameter with the template ARGUMENT NODE AS WRITTEN,
    // so `template <class T> struct O : T {}; O<decltype(a)> o;`
    // instantiates with `BaseSpec(DecltypeExpr(a))` even though the
    // instance key spells the resolved `O<A>`. `resolve_class_decl`
    // only walks name shapes, so `d` came back NULL, the base was
    // recorded null, and the whole base subobject vanished — every
    // inherited member (including the `operator()` the
    // `overloaded{...}` idiom calls) lowered to a Placeholder.
    // `lower_type` already types a DecltypeExpr operand off its
    // pinned `resolved_decl`.
    if (!base && name.kind == NodeKind::DecltypeExpr) {
        TypePtr bt = lower_type(name);
        if (bt && bt->kind == TypeKind::Struct) base = bt->class_def;
    }
    cls.bases.push_back(base);
    cls.base_is_virtual.push_back(is_virtual);
    cls.base_is_dependent.push_back(st_.base_spec_was_dependent(&base_spec));
    // Access: the BaseSpec rule parks the access keyword in
    // `keyword_id`, leaving it Invalid when unspecified — in which
    // case the default is public for a `struct` and private for a
    // `class` ([class.access.base]/2). Only handler matching reads
    // this back (#568 stage F).
    bool is_public;
    switch (base_spec.keyword_id) {
        case KeywordId::Public:    is_public = true;  break;
        case KeywordId::Private:
        case KeywordId::Protected: is_public = false; break;
        default:
            is_public = cls.ast_back
                && cls.ast_back->keyword_id == KeywordId::Struct;
            break;
    }
    cls.base_is_public.push_back(is_public);
}

namespace {

// #1300 — the two flattening passes below both build a class's
// transitive answer by reading its DIRECT bases' already-flattened
// state (`base->methods` for the method lookup set,
// `base->virtual_subobjects` for the shared-vbase layout). That is
// only correct if every base was flattened BEFORE the class itself.
//
// `module_->classes` is registration order, which for a class
// template INSTANCE is INSTANTIATION order: `C<int> c;` with
// `C<T> : B<T> : A<T>` files `C<int>` first, then `B<int>`, then
// `A<int>` — exactly reversed. So `C<int>` was flattened while
// `B<int>` still held only what it declared itself, and everything
// `B<int>` inherits from `A<int>` never reached `C<int>`: a
// grandparent's member came out as `Placeholder "method not found"`,
// and a virtual base one level further up was missing from the
// most-derived layout. A non-template chain worked because classes
// are collected in DECLARATION order there, which IS bases-first.
//
// `bases_first_order` is that order, computed once per pass: a
// depth-first post-order over the base graph. `done` memoizes and
// `active` breaks a cycle in a malformed graph. A base that never
// reached `module_->classes` is included too — the flattening step
// each caller runs is guarded by its own idempotency check.
void collect_bases_first(Class* cls, std::vector<Class*>& out,
                         std::unordered_set<Class*>& done,
                         std::unordered_set<Class*>& active) {
    if (!cls) return;
    if (done.count(cls)) return;
    if (!active.insert(cls).second) return;  // cycle guard
    for (Class* base : cls->bases) {
        collect_bases_first(base, out, done, active);
    }
    active.erase(cls);
    done.insert(cls);
    out.push_back(cls);
}

std::vector<Class*> bases_first_order(
        const std::vector<std::unique_ptr<Class>>& classes) {
    std::vector<Class*> out;
    out.reserve(classes.size());
    std::unordered_set<Class*> done;
    std::unordered_set<Class*> active;
    for (const auto& c : classes) {
        collect_bases_first(c.get(), out, done, active);
    }
    return out;
}

}  // namespace

void Lowerer::flatten_class_fields(const Node& /*root*/) {
    // Bases first, NOT `module_->classes` order — see
    // `bases_first_order` above (#1300): step 1 reads each direct
    // base's `virtual_subobjects`, which is only populated once that
    // base has been through this loop.
    flatten_started_ = true;
    for (Class* cls : bases_first_order(module_->classes)) {
        if (cls) flatten_one_class(cls);
    }
}

void Lowerer::flatten_one_class(Class* cls) {
    {
        // CB-183.c — idempotency guard: a class that has been
        // flattened is not flattened again; running again would double
        // the subobject slots. The on-demand class-collection path in
        // `try_instantiate_ctor_template` re-invokes
        // `flatten_class_fields` after adding a single new class so the
        // new instance picks up its layout, but the existing entries
        // must stay untouched. #2300 T4 re-review N1: the test is the
        // `flattened` stamp, not "no fields yet" — an empty class has
        // none either way — and a class being flattened (`flattening_`)
        // is not entered twice.
        if (cls->flattened || flattening_.count(cls)) return;
        flattening_.insert(cls);
        // Bases first (the walk below reads their `virtual_subobjects`):
        // `bases_first_order` already orders the main loop so, but a
        // class flattened ON DEMAND (`flatten_for_layout`) is reached
        // out of that order.
        for (Class* b : cls->bases)
            if (b) flatten_one_class(b);
        // Step 1: compute the transitive virtual-subobject set.
        // Declaration-order DFS over the base graph; each Class*
        // recorded once (the most-derived class controls layout
        // of shared virtual bases — see [class.mi]).
        std::vector<Class*> vbases;
        auto add_vbase = [&](Class* v) {
            for (Class* existing : vbases) {
                if (existing == v) return;
            }
            vbases.push_back(v);
        };
        for (std::size_t i = 0; i < cls->bases.size(); ++i) {
            Class* base = cls->bases[i];
            if (!base) continue;
            for (Class* v : base->virtual_subobjects) add_vbase(v);
            if (cls->base_is_virtual[i]) add_vbase(base);
        }
        cls->virtual_subobjects = std::move(vbases);

        // Step 2: build `nv_fields` = subobject layout. One slot
        // per direct non-virtual base (nested — each slot stores a
        // Value of that base's struct type, with its OWN complete
        // layout payload), then this class's own data members.
        for (std::size_t i = 0; i < cls->bases.size(); ++i) {
            Class* base = cls->bases[i];
            if (!base) continue;
            if (cls->base_is_virtual[i]) continue;
            Field f;
            f.name = base->name;
            f.type = module_->types.struct_of(base);
            f.start_loc = cls->start_loc;
            cls->nv_fields.push_back(std::move(f));
            cls->nv_field_origin.push_back(base);
            cls->nv_field_init_ast.push_back(nullptr);
            cls->nv_field_union_rep.push_back(-1);
        }
        const Node* body = find_classbody(*cls->ast_back);
        cls->incomplete = body == nullptr;
        if (body) {
            // `lower_type` looks up alias names (`using
            // const_pointer = const value_type*;`) through
            // `current_scope_` — without anchoring it to the
            // class's own scope, lookup runs from root, never
            // finds class-scope aliases, and falls back to a null
            // type. That null type later trips
            // "subscript: base has no type" on `data_[pos]` for
            // any container declaring its pointer member through
            // an alias. Save/restore around the body walk so we
            // don't perturb whatever scope the surrounding
            // collection pass was using.
            Scope* saved_scope = current_scope_;
            if (Scope* cs = st_.scope_for(cls->ast_back)) {
                current_scope_ = cs;
            }
            // Walk the member list. Recursive because an ANONYMOUS
            // union / struct member (`union { int i; long l; };`)
            // declares no type name and no object — [class.union.anon]
            // says its members are members of the ENCLOSING class, so
            // its body's data members must land in this class's
            // layout. `scope_builder::register_struct_decl` already
            // injects those names into the enclosing class SCOPE
            // (same `children.front() == ClassBody` test), so without
            // the matching layout injection lookup succeeded while
            // the field did not exist and every use lowered to
            // `Placeholder "member is not a data field"` (#585).
            // #685 — union storage tracking. `union_anchor` is the
            // declaration node of the union whose storage the members
            // being collected share: the class itself for a named
            // union, the anonymous `union { … };` member's ClassDecl
            // for the flattened case, null when the members have
            // storage of their own. All members under one anchor map
            // to the first slot the anchor produced.
            std::map<const Node*, int> union_rep_of;
            // #2300 T4 — the innermost anonymous struct / union being
            // collected (`Field::anon_anchor`), for the layout.
            const Node* anon_cur = nullptr;
            std::function<void(const Node&, const Node*)> collect_body =
                [&](const Node& b, const Node* union_anchor) {
                auto union_rep = [&]() {
                    if (!union_anchor) return -1;
                    auto it = union_rep_of.find(union_anchor);
                    if (it != union_rep_of.end()) return it->second;
                    const int rep = static_cast<int>(cls->nv_fields.size());
                    union_rep_of.emplace(union_anchor, rep);
                    return rep;
                };
                for (const auto& c : b.children) {
                    if (!c) continue;
                    // A non-static data member may still carry a
                    // declaration modifier — `mutable int cache;` — and
                    // the parser then wraps the VarDecl in a
                    // `DeclModifierList`. Without peeling the wrapper the
                    // member never enters the layout, so every use of it
                    // lowers to `Placeholder "member is not a data
                    // field"`. `static` members are storage rather than
                    // layout (collect_static_data_members owns them) and
                    // a hidden friend is not a member at all, so both
                    // stay excluded. #499.
                    const Node* m = c.get();
                    bool modifiers_ok = true;
                    // #1129 — `mutable` is the one modifier that CANCELS
                    // the member's `const` for [expr.ref]/6 purposes
                    // ([dcl.stc]/9), and it lives on this same wrapper.
                    bool saw_mutable = false;
                    std::int64_t member_align = 0;
                    bool member_refused = false;
                    bool member_packed = false;
                    bool no_unique_addr = false;
                    while (m && m->kind == NodeKind::DeclModifierList) {
                        DeclMods mods = collect_mods(*m);
                        if (mods.is_static || mods.is_friend) {
                            modifiers_ok = false;
                            break;
                        }
                        for (std::size_t k = 0; k < m->children.size(); ++k) {
                            const Node* mk = m->children[k].get();
                            if (mk && mk->kind == NodeKind::TokenKw
                                && mk->keyword_id == KeywordId::Mutable) {
                                saw_mutable = true;
                            }
                            if (mk && mk->kind == NodeKind::AttributeList) {
                                // #2300 T4 review N1 — a GNU layout
                                // attribute the engine does not model:
                                // the member, hence the class, has no
                                // layout (`align_req` -1).
                                LayoutAttributes attributes;
                                read_layout_attributes(*mk, attributes);
                                member_packed = member_packed || attributes.packed;
                                member_refused = member_refused || attributes.unmodelled;
                                for (const NodePtr& operand : attributes.aligned) {
                                    const std::int64_t v = alignas_value(*operand);
                                    if (v < 0) member_refused = true;
                                    else member_align = std::max(member_align, v);
                                }
                                for (const auto& at : mk->children) {
                                    if (at && at->kind == NodeKind::NameRef
                                        && at->text == "no_unique_address") {
                                        no_unique_addr = true;
                                    }
                                }
                            }
                            // #785 — `alignas(…)` on the member: the
                            // alignas-spec rule keeps the argument as
                            // the keyword's next sibling.
                            const Node* arg = k + 1 < m->children.size()
                                                  ? m->children[k + 1].get()
                                                  : nullptr;
                            if (mk && mk->kind == NodeKind::TokenKw
                                && mk->keyword_id == KeywordId::Alignas
                                && arg
                                && (arg->kind == NodeKind::ParenExpr
                                    || arg->kind == NodeKind::ParenGroup)) {
                                const std::int64_t v = alignas_value(*arg);
                                if (v < 0) member_refused = true;
                                else member_align = std::max(member_align, v);
                            }
                        }
                        m = wrapped_decl(*m);
                    }
                    if (!modifiers_ok || !m) continue;
                    // Anonymous union / struct member: no name child, so
                    // the ClassBody is the first child. Recurse — an
                    // anonymous struct nested in an anonymous union (the
                    // common tagged-variant idiom) injects transitively.
                    // A member of anonymous CLASS TYPE that does declare
                    // an object (`union { int i; } u;`) is NOT this
                    // shape: the parser gives it a synthetic
                    // `__anon_class_N` name child and a separate VarDecl,
                    // which the data-member arm below picks up as usual.
                    if (m->kind == NodeKind::ClassDecl
                        && !m->children.empty()
                        && m->children.front()
                        && m->children.front()->kind == NodeKind::ClassBody) {
                        // An anonymous UNION opens a new shared
                        // storage; an anonymous STRUCT inside one
                        // gives its members distinct offsets within
                        // that storage, which this slot model cannot
                        // express — collect them unaliased rather
                        // than pretend they overlap (#685).
                        cls->anon_records.push_back(Class::AnonRecord{
                            m, anon_cur, m->keyword_id == KeywordId::Union});
                        const Node* saved_anon = anon_cur;
                        anon_cur = m;
                        collect_body(*m->children.front(),
                                     m->keyword_id == KeywordId::Union
                                         ? m : nullptr);
                        anon_cur = saved_anon;
                        continue;
                    }
                    if (is_data_member_decl(*m)) {
                        if (m->children.size() < 2) continue;
                        const std::size_t unread_before = unread_met_;
                        Field f;
                        f.name = m->children[1]->text;
                        f.type = lower_type(*m->children[0]);
                        f.start_loc = m->start_loc;
                        // #2095 — a CLASS member, and (#2614) an ARRAY one:
                        // the spilled declaration builds every element in
                        // the member, so the frame must not default-construct
                        // them first; a scalar member keeps the frame's own
                        // (no-op) construction.
                        f.constructed_by_owner = m->is_init_assign && f.type
                            && (f.type->kind == TypeKind::Struct
                                || f.type->kind == TypeKind::Array);
                        // c8 (#1735) — a data member written as
                        // `[ns::]X<args>::m` (any declarator) where the
                        // class template `X` has no definition anywhere:
                        // the class definition itself is ill-formed
                        // ([temp.inst]/1-2). Judged for a class that is
                        // not instance code only — its definition is ill-
                        // formed whether or not it is used; a member of
                        // instance code (`from_instance`: an instance, a
                        // class nested in one or local to one's member) is
                        // instantiated only when the class must be
                        // complete, which this collector (it lowers every
                        // instance it was handed) cannot tell — silent,
                        // one-sided.
                        if (!f.type && m->children[0]
                            && !from_instance(cls)) {
                            if (const std::string* tid =
                                    undefined_template_member_head(*m->children[0])) {
                                report_lowering_error(
                                    diag_loc(*m->children[0]),
                                    "implicit instantiation of undefined template '"
                                        + *tid + "'");
                            }
                        }
                        // #1129 — see `Field::is_const`. The declared
                        // type node is the only place the `const` is
                        // legible: `lower_type` returns a cv-free
                        // `TypePtr`, so without this bit nothing
                        // downstream can tell `C m;` from `const C cm;`
                        // and `static_cast<W&&>(w).cm` MOVED out of a
                        // live object's const member.
                        f.is_mutable = saw_mutable;
                        // -1: the member's alignment cannot be stated
                        // (an `alignas` that does not evaluate, a layout
                        // attribute the engine does not model) — the
                        // class gets no layout, never one that ignores it.
                        f.align_req = member_refused ? -1 : member_align;
                        f.no_unique_address = no_unique_addr;
                        f.packed = member_packed;
                        // Its type is an alias with GNU's `aligned`, which may lower the alignment.
                        if (const std::int64_t v = alignment_of_alias(*m->children[0]); v != 0) {
                            flatten_for_layout(f.type);
                            f.packed = f.packed || (v > 0 && v < type_byte_align(module_->target, f.type));
                            f.align_req = v < 0 || f.align_req < 0 ? -1 : std::max(f.align_req, v);
                        }
                        f.anon_anchor = anon_cur;
                        f.type_ast = m->children[0].get();
                        // `const C a[2]` is an array of const elements.
                        const Node* element = m->children[0].get();
                        while (element && element->kind == NodeKind::ArrayType
                               && !element->children.empty())
                            element = element->children[0].get();
                        f.is_const = !saw_mutable
                            && is_const_type(element);
                        // A BitFieldDecl's children are
                        // `[Type, Name, Width, Init?]` — one slot MORE
                        // than a plain member, so the default-member
                        // initializer sits at children[3], not [2]
                        // (#625: reading the width as the initializer
                        // made `unsigned b : 5;` start life at 5).
                        std::size_t init_idx = 2;
                        if (m->kind == NodeKind::BitFieldDecl) {
                            init_idx = 3;
                            // [class.bit]: a store truncates to the
                            // field's width and a read extracts exactly
                            // those bits. Model that by narrowing the
                            // field's storage type to N bits — every
                            // binding point (assignment, var init,
                            // parameter, return) already masks/sign-
                            // extends an integer to its destination
                            // type's width, and the ONE promotion rule
                            // (arith_conv.h `promoted_int_kind_of`)
                            // gives it the [conv.prom]/5 promotion by
                            // its width in arithmetic.
                            // Unnamed bit-fields (`unsigned : 3;`) keep
                            // a whole slot as padding: children[1] is
                            // the width, not a name, so nothing can
                            // refer to them anyway. The width may be a
                            // NameRef itself (`int : N;`), so the child
                            // count tells: `[Type, Width]` unnamed
                            // (rules/bit_field_decl.cpp).
                            // #785 — the layout packs bit-fields into
                            // allocation units of the DECLARED type.
                            const bool named =
                                m->children.size() >= 3
                                && m->children[1]->kind == NodeKind::NameRef;
                            const Node* width =
                                named ? (m->children.size() >= 3
                                             ? m->children[2].get()
                                             : nullptr)
                                      : m->children[1].get();
                            f.bit_unit = f.type;
                            f.bit_unnamed = !named;
                            if (width) {
                                const std::int64_t w = bit_field_width(*width);
                                if (named && w == 0 && unfoldable_bounds_reported_.insert(width).second)
                                    add_error(*module_, diag_loc(*width), current_fn_, "a bit-field with a name has the width 0");
                                const std::int64_t most = std::max<std::int64_t>(
                                    64, f.type ? int_value_bits(module_->target.info, f.type) : 0);
                                if (w >= 0 && w <= most && f.type
                                    && (f.type->kind == TypeKind::Int
                                        || f.type->kind == TypeKind::Bool)) {
                                    f.bit_width = static_cast<std::int32_t>(w);
                                }
                            }
                            if (named && width) {
                                f.type = narrow_to_bit_field(
                                    f.type, *width,
                                    m->children.empty() ? nullptr
                                                        : m->children[0].get());
                            }
                        }
                        if (unread_met_ != unread_before) f.align_req = -1;   // no layout before the backend was asked
                        cls->nv_field_union_rep.push_back(union_rep());
                        cls->nv_fields.push_back(std::move(f));
                        cls->nv_field_origin.push_back(cls);
                        // Capture the optional default-member
                        // initializer (`= 5;` / `{42};`). Lowered later
                        // in `lower_member_initializers`.
                        const Node* init_ast = nullptr;
                        if (m->children.size() > init_idx
                            && m->children[init_idx]) {
                            init_ast = m->children[init_idx].get();
                        }
                        // #2802 — a closure's init-capture is NOT a
                        // default member initializer: it is evaluated
                        // once, by the lambda-expression, which direct-
                        // initialises the member ([expr.prim.lambda.
                        // capture]/6, /15 — the `Construct` child
                        // lower_expr builds from the capture itself).
                        // `lower_lambdas` parks the initializer on the
                        // synthesized member only so the capture's
                        // `auto` can be deduced; recorded here it made
                        // every storage build of the closure (a member
                        // of an aggregate `Holder<F>{c}`, of a class
                        // whose ctor says `f(x)`, std::function's
                        // holder) evaluate it a second time, and leak
                        // any object it built.
                        if (init_ast && class_is_lambda_closure(cls)) {
                            init_ast = nullptr;
                        }
                        cls->nv_field_init_ast.push_back(init_ast);
                    }
                }
            };
            // A named `union U { … };` shares one storage across all
            // of its own members, exactly like the anonymous form —
            // the class node itself is the anchor (#685).
            collect_body(*body,
                         cls->ast_back->keyword_id == KeywordId::Union
                             ? cls->ast_back : nullptr);
            // #785 — the class-head `alignas(…)`: a `(TokenKw alignas
            // (paren))` child of the ClassDecl (class-decl rule).
            // #2300 T4 review B2 / N1: -1 = no layout (an `alignas` that
            // does not evaluate, a class-head layout attribute the engine
            // does not model).
            for (const auto& c : cls->ast_back->children) {
                if (c && c->kind == NodeKind::TokenKw
                    && c->keyword_id == KeywordId::Alignas
                    && c->children.size() == 1 && c->children[0]
                    && cls->align_req >= 0) {
                    const std::int64_t v = alignas_value(*c->children[0]);
                    cls->align_req = v < 0 ? -1 : std::max(cls->align_req, v);
                }
            }
            if (cls->ast_back->unmodelled_layout_attribute) cls->align_req = -1;
            current_scope_ = saved_scope;
        }

        // Step 3: assemble the most-derived layout — one slot per
        // shared virtual base subobject (nested Value of vbase
        // type), then `nv_fields`. find_field's complete-mode
        // search may walk the vbase slots; subobj-mode (used when
        // recursing into a nested base subobject) skips them so
        // diamonds resolve to the one most-derived vbase copy.
        for (Class* v : cls->virtual_subobjects) {
            Field f;
            f.name = v->name;
            f.type = module_->types.struct_of(v);
            f.start_loc = cls->start_loc;
            cls->fields.push_back(std::move(f));
            cls->field_origin.push_back(v);
            cls->field_init_ast.push_back(nullptr);
            cls->field_union_rep.push_back(-1);
        }
        // The vbase slots pushed above shift every `nv_fields` index
        // by their count, so rebase the union representatives (#685).
        const int nv_base = static_cast<int>(cls->fields.size());
        for (std::size_t k = 0; k < cls->nv_fields.size(); ++k) {
            cls->fields.push_back(cls->nv_fields[k]);
            cls->field_origin.push_back(cls->nv_field_origin[k]);
            cls->field_init_ast.push_back(cls->nv_field_init_ast[k]);
            const int rep = k < cls->nv_field_union_rep.size()
                                ? cls->nv_field_union_rep[k] : -1;
            cls->field_union_rep.push_back(rep < 0 ? -1 : rep + nv_base);
        }
        cls->field_init_ir.resize(cls->fields.size());
        cls->flattened = true;
        flattening_.erase(cls);
    }
}

// #2300 T4 re-review N1 — a layout question asked WHILE classes are being
// flattened names a class the main loop may not have reached yet (it runs
// bases first, otherwise in collection order): `struct alignas(Q<int>) AQ`
// with `Q<int>` collected after `AQ`, a member `alignas(Q<int>)`, a
// `char buf[sizeof(Q<int>)]` member. Such a class has no layout yet
// (`Class::flattened`), so flatten it — and, since its layout reads them,
// the classes of its by-value members — before asking. Never before
// `flatten_class_fields` began (the bases are resolved by then).
// `class_declares_dynamic` before the class's member functions are
// collected: read off the class body's `virtual` specifiers. An overrider
// not spelled `virtual` is caught through the base that declares it.
static bool declared_dynamic_by_ast(const Class& c, int depth) {
    if (depth > 64) return false;
    for (std::size_t k = 0; k < c.base_is_virtual.size(); ++k)
        if (c.base_is_virtual[k]) return true;
    for (const Class* b : c.bases)
        if (b && declared_dynamic_by_ast(*b, depth + 1)) return true;
    if (!c.ast_back) return false;
    for (const auto& body : c.ast_back->children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& member : body->children) {
            const Node* m = member.get();
            while (m && m->kind == NodeKind::DeclModifierList) {
                for (const auto& k : m->children)
                    if (k && k->kind == NodeKind::TokenKw
                        && k->keyword_id == KeywordId::Virtual)
                        return true;
                m = m->children.empty() ? nullptr : m->children.back().get();
            }
        }
    }
    return false;
}

void Lowerer::flatten_for_layout(TypePtr t) {
    if (!flatten_started_) return;
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    if (!t || t->kind != TypeKind::Struct || !t->class_def) return;
    Class* c = t->class_def;
    if (layout_ready_.count(c)) return;
    flatten_one_class(c);
    if (!c->flattened) return;      // being flattened: a class containing itself
    layout_ready_.insert(c);
    // #3279 — its vtable is built later, and the vptr counts already.
    c->declared_dynamic = declared_dynamic_by_ast(*c, 0);
    // Its `fields` hold a slot per base and virtual base too.
    for (const Field& f : c->fields) flatten_for_layout(f.type);
}

void Lowerer::flatten_class_methods() {
    // #852 — drop a `volatile`-qualified member that has a plain
    // twin, BEFORE anything selects among them.
    //
    // The parser absorbs a member's `volatile` cv-qualifier and drops
    // it (nothing in cpplet models volatile; see
    // `absorb_cv_qualifier_seq`, parser/rule_helpers.h), recording
    // only `Node::is_volatile_method`. So `f() volatile` reaches the
    // IR indistinguishable from an `f()` declared alongside it: same
    // name, same const-ness, same arity, same body behaviour. A class
    // that declares the PAIR — which [atomics.types.operations]
    // requires of every `std::atomic` member, and std/atomic duly
    // spells ~48 times — would make every call to it ambiguous
    // ("ambiguous member 'store' …"), or dispatch to whichever half
    // sorted first (`a = p` picking the DELETED
    // `operator=(const atomic&) volatile` over `operator=(T*)`).
    //
    // Pruning here rather than in a picker is deliberate: every
    // member-call and operator-target resolver in the IR layer walks
    // `cls->methods` (callable_select's `find_method`,
    // bind_callsites' six candidate scans), so one prune covers them
    // all and no two of them can drift.
    //
    // The twin test is name + const-ness + parameter count, NOT
    // parameter types. That is deliberately loose, and it is never
    // WORSE than the status quo it restores: before #852 taught the
    // member-declarator rules to fold `volatile` at all, such a
    // member failed to parse and so was not a candidate anywhere.
    // A volatile member with no plain twin — #852's own shape — is
    // untouched and stays callable. A conversion function keeps both:
    // `pick_scalar_conversion` asks which one a volatile object takes.
    //
    // Idempotent (a pruned duplicate is simply not there the second
    // time), which the on-demand re-run from
    // `try_instantiate_ctor_template` needs. The `ir::Function` keeps
    // its slot in `module_->functions`; only its membership in the
    // class's lookup set goes away.
    for (const auto& cls : module_->classes) {
        if (!cls) continue;
        auto has_plain_twin = [&](const Function* v) {
            for (const Function* o : cls->methods) {
                if (!o || o == v) continue;
                if (o->owning_class != cls.get()) continue;
                if (o->ast_back && o->ast_back->is_volatile_method) continue;
                if (o->name != v->name) continue;
                if (o->is_const_method != v->is_const_method) continue;
                if (o->params.size() != v->params.size()) continue;
                return true;
            }
            return false;
        };
        std::vector<Function*> kept;
        kept.reserve(cls->methods.size());
        for (Function* m : cls->methods) {
            if (m && m->owning_class == cls.get()
                && m->ast_back && m->ast_back->is_volatile_method
                && !is_conversion_op(m) && has_plain_twin(m)) {
                continue;
            }
            kept.push_back(m);
        }
        if (kept.size() != cls->methods.size()) cls->methods = std::move(kept);
    }

    // For each class, prepend inherited methods (in base declaration
    // order). Own methods were already appended by collect_functions
    // during Phase B — we insert at the front so the order remains
    // bases-first / own-last, matching the field layout convention.
    // Methods reached through a virtual base appear only once even
    // if multiple paths inherit them (Function* identity dedup),
    // mirroring the field-flattening rule for virtual subobjects.
    //
    // The walk is BASE-FIRST, not `module_->classes` order — see
    // `bases_first_order` above (#1300): a base contributes what IT
    // inherited only once the base itself has been flattened, so in
    // registration order a template instance lost every member of its
    // GRANDparent.
    for (Class* cls : bases_first_order(module_->classes)) {
        if (!cls) continue;
        // CB-183.d — idempotency: a class whose own methods are
        // already preceded by foreign-owning_class entries has been
        // flattened. The on-demand class-collect path in
        // `try_instantiate_ctor_template` re-runs this helper after
        // adding a single new class; existing classes must stay
        // untouched.
        bool already_flattened = false;
        for (Function* m : cls->methods) {
            if (m && m->owning_class && m->owning_class != cls) {
                already_flattened = true;
                break;
            }
        }
        if (already_flattened) continue;
        std::vector<Function*> inherited;
        auto add_unique = [&](Function* f) {
            if (!f) return;
            for (Function* existing : inherited) {
                if (existing == f) return;
            }
            inherited.push_back(f);
        };
        for (Class* base : cls->bases) {
            if (!base) continue;
            for (Function* m : base->methods) add_unique(m);
        }
        if (inherited.empty()) continue;
        cls->methods.insert(cls->methods.begin(),
                            inherited.begin(), inherited.end());
    }
}

namespace {

// Is `base` a (direct or indirect, virtual or not) base class of
// `derived`?  A local BFS: the covariant-return test below only
// needs the yes/no, and it runs while vtables are being built —
// before `flatten_class_fields` results can be trusted for every
// class in the module — so it walks the CLASS graph (`bases` /
// `virtual_subobjects`) rather than the field layout the Lowerer's
// `path_to_subobject` indexes.
bool return_class_derives_from(const Class* derived, const Class* base) {
    if (!derived || !base || derived == base) return false;
    std::vector<const Class*> work{derived};
    std::vector<const Class*> seen;
    while (!work.empty()) {
        const Class* c = work.back();
        work.pop_back();
        if (!c) continue;
        if (std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
        seen.push_back(c);
        if (seen.size() > 256) return false;  // malformed-graph backstop
        for (const Class* b : c->bases) {
            if (b == base) return true;
            work.push_back(b);
        }
        for (const Class* vb : c->virtual_subobjects) {
            if (vb == base) return true;
            work.push_back(vb);
        }
    }
    return false;
}

}  // namespace

// [class.virtual]/8 — covariant return types. `D::f` overrides
// `B::f` even with a DIFFERENT return type, provided both returns
// are pointers to classes (or both references to classes, of the
// same form), and the class `D::f` returns is derived from the one
// `B::f` returns. cv-qualification is not part of the check here
// because the IR type system carries no cv bit at all.
bool is_covariant_return(TypePtr base_ret, TypePtr derived_ret) {
    if (!base_ret || !derived_ret) return false;
    if (base_ret->kind != derived_ret->kind) return false;
    if (base_ret->kind == TypeKind::Reference
        && base_ret->ref_is_rvalue != derived_ret->ref_is_rvalue) {
        return false;
    }
    if (base_ret->kind != TypeKind::Pointer
        && base_ret->kind != TypeKind::Reference) {
        return false;
    }
    TypePtr b = base_ret->pointee;
    TypePtr d = derived_ret->pointee;
    if (!b || !d) return false;
    if (b->kind != TypeKind::Struct || d->kind != TypeKind::Struct) {
        return false;
    }
    return return_class_derives_from(d->class_def, b->class_def);
}

// Two virtuals match for "override" purposes if they share a
// name, take the same param-type sequence (excluding the
// implicit `this`, which is `Base*` vs `Derived*`), and have
// return types that are either identical or COVARIANT (#759).
// [class.virtual]/2 also requires the SAME cv-qualification and
// ref-qualifier of the implicit object parameter (H6 residue (b)):
// `virtual g()` and `virtual g() const` are two slots, and a derived
// `g()` overrides only the first — before, it took the first slot
// whose name and parameters matched, so with both overridden the
// const one replaced the non-const slot and `d.g()` / `cb.g()` ran the
// wrong body.
bool Lowerer::matches_override(Function* base, Function* derived) {
    if (!base || !derived) return false;
    if (!base->is_destructor
        && (base->is_const_method != derived->is_const_method
            || base->ref_qualifier != derived->ref_qualifier)) {
        return false;
    }
    // Destructors override across differing names — `~Base` and
    // `~Derived` are spelled per the owning class but represent
    // the same override slot per [class.virtual].
    if (base->is_destructor || derived->is_destructor) {
        if (base->is_destructor != derived->is_destructor) return false;
    } else {
        if (base->name != derived->name) return false;
    }
    if (base->params.size() != derived->params.size()) return false;
    for (std::size_t i = 1; i < base->params.size(); ++i) {
        if (base->params[i]->type != derived->params[i]->type) {
            return false;
        }
    }
    if (base->return_type != derived->return_type
        && !is_covariant_return(base->return_type, derived->return_type)) {
        return false;
    }
    return true;
}

// Build each class's vtable. A class's own slots are seeded from
// its bases' vtables, so every base must have been through this
// loop before the class itself — the walk is `bases_first_order`,
// NOT `module_->classes` order (#1300, the THIRD walker with that
// requirement after the two flatteners above). The old comment
// here claimed module order was already bases-first "because C++
// forbids inheriting from a not-yet-defined class"; that holds for
// SOURCE classes but not for class-template INSTANCES, whose
// registration order is INSTANTIATION order — `C<T> : B<T> : A<T>`
// with `C<int> c;` files C<int> before B<int>, so C<int> copied an
// empty `B<int>->vtable` and ended up with NO vtable at all. Every
// virtual call on such an object then fell to the interpreter's
// `dynamic_method_lookup` fallback (cps_interp.cpp), which resolves
// by name rather than by slot — a silently wrong override.
// For multi-inheritance with virtuals we append every base's vtable
// in BaseSpec order — slot dispatch through the first base stays
// correct; dispatch through later bases would need multi-vtable +
// this-pointer adjustment and sits with Phase 5e.
void Lowerer::build_vtables() {
    // #3235 — a layout asked for BEFORE this pass (an `alignas(T)` or a
    // `sizeof` evaluated while classes are flattened, `flatten_for_layout`)
    // saw every class without its vtable, so a class with virtual
    // functions was laid out as a non-dynamic one. Its own cached layout
    // notices the change (`Class::Layout::dynamic` is part of its key),
    // but the layout of a class built on it — a derived class, a class
    // with a member of its type — does not: `struct VB : virtual B` kept
    // a 4-byte `B` part and was 16 bytes instead of 32. When a class
    // whose layout was computed gains its vtable here, every cached
    // layout of the module is dropped and recomputed on its next use.
    bool layout_went_stale = false;
    for (Class* cls : bases_first_order(module_->classes)) {
        if (!cls) continue;
        // CB-183.d — idempotency: skip classes whose vtable was
        // already built (re-run from `try_instantiate_ctor_template`
        // for newly-collected class instances must not append again).
        if (!cls->vtable.empty()) continue;

        // Append each direct base's vtable, deduping by Function*
        // identity so a virtual base reached through multiple
        // inheritance paths contributes its entries exactly once.
        auto already_in_vtable = [&](Function* m) {
            for (Function* existing : cls->vtable) {
                if (existing == m) return true;
            }
            return false;
        };
        for (Class* base : cls->bases) {
            if (!base) continue;
            for (Function* m : base->vtable) {
                if (!already_in_vtable(m)) cls->vtable.push_back(m);
            }
        }
        for (Function* m : cls->methods) {
            if (!m || m->owning_class != cls) continue;
            // Check inherited vtable for an override target FIRST
            // — C++ overrides are implicitly virtual when the base
            // method is, even without the `virtual` keyword on the
            // derived declaration.
            int slot = -1;
            for (std::size_t i = 0; i < cls->vtable.size(); ++i) {
                if (matches_override(cls->vtable[i], m)) {
                    slot = static_cast<int>(i);
                    break;
                }
            }
            if (slot >= 0) {
                m->is_virtual = true;          // implicit override
                cls->vtable[slot] = m;
                if (m->vtable_slot < 0) m->vtable_slot = slot;
                continue;
            }
            // Brand new virtual — only if the user wrote `virtual`.
            if (!m->is_virtual) continue;
            cls->vtable.push_back(m);
            if (m->vtable_slot < 0) {
                m->vtable_slot =
                    static_cast<int>(cls->vtable.size() - 1);
            }
        }
        if (!cls->vtable.empty() && cls->layout.valid && !cls->layout.dynamic)
            layout_went_stale = true;
    }
    if (layout_went_stale)
        for (const auto& c : module_->classes)
            if (c) c->layout.valid = false;
}

namespace {
// [class.virtual]/8 — does the covariant return of `derived` (overriding
// `base`) need its pointer moved to the base's return type? Itanium gives
// such an override a slot of its own (2.5.2) — only when the conversion
// is not the identity: a base at a non-zero offset, or a virtual one.
bool return_needs_adjustment(const ::target::Target& tg, const Function* base,
                             const Function* derived,
                             std::int64_t* offset_out = nullptr,
                             bool* virtual_out = nullptr) {
    if (offset_out) *offset_out = 0;
    if (virtual_out) *virtual_out = false;
    TypePtr rb = base->return_type;
    TypePtr rd = derived->return_type;
    if (!rb || !rd || rb == rd) return false;
    if (rb->kind != rd->kind
        || (rb->kind != TypeKind::Pointer && rb->kind != TypeKind::Reference))
        return false;
    TypePtr pb = rb->pointee;
    TypePtr pd = rd->pointee;
    if (!pb || !pd || pb->kind != TypeKind::Struct || pd->kind != TypeKind::Struct
        || !pb->class_def || !pd->class_def || pb->class_def == pd->class_def)
        return false;
    std::int64_t off = 0;
    if (base_subobject_offset(tg, pd->class_def, pb->class_def, off)) {
        if (offset_out) *offset_out = off;
        return off != 0;
    }
    // Through a virtual base (or ambiguous): never the identity, and not a
    // constant of the class — the thunk converts the returned pointer at
    // run time (#2300 T7d-3, the executor's `upcast`).
    if (virtual_out) *virtual_out = true;
    return true;
}

}  // namespace

// #2300 T7d-3 — may `a` and `b` share a vcall offset (Itanium 2.5.2;
// clang's `MethodsCanShareVCallOffset`)? Two destructors always; else the
// same name, parameter types and qualifiers — `matches_override` without
// its return-type rule, since the two need not override each other.
bool same_virtual_signature(const Function* a, const Function* b) {
    if (a->is_destructor || b->is_destructor) return a->is_destructor && b->is_destructor;
    if (a->name != b->name || a->is_const_method != b->is_const_method
        || a->ref_qualifier != b->ref_qualifier || a->params.size() != b->params.size())
        return false;
    for (std::size_t i = 1; i < a->params.size(); ++i)
        if (!a->params[i] || !b->params[i] || a->params[i]->type != b->params[i]->type)
            return false;
    return true;
}

namespace {

void collect_ancestors(Class* cls, std::vector<Class*>& out) {
    for (Class* b : cls->bases) {
        if (!b || std::find(out.begin(), out.end(), b) != out.end()) continue;
        out.push_back(b);
        collect_ancestors(b, out);
    }
}
}  // namespace

// #2300 T7d-1 — the C++ ABI's view of every dynamic class
// (docs/design/interp-byte-heap.md §3 T7d-1): the virtual functions it
// declares, in declaration order, each listing every function of every
// base it overrides (cpplet's own override rule, `matches_override`), and
// the vtable group the target's ABI lays out from them. Bases first, so
// a base's set exists when a derived class names it.
void Lowerer::build_abi_vtables() {
    const ::target::Target& tg = module_->target;
    // #2300 T7d-3 — the signature ids (`VirtualFunctionShape::signature`):
    // one per class of `same_virtual_signature`, by name.
    std::unordered_map<std::string_view, std::vector<std::pair<const Function*, std::uint32_t>>>
        sigs;
    std::uint32_t next_sig = 1;
    const std::uint32_t dtor_sig = next_sig++;
    auto signature_of = [&](const Function* m) -> std::uint32_t {
        if (m->is_destructor) return dtor_sig;
        auto& v = sigs[m->name];
        for (const auto& [f, id] : v)
            if (same_virtual_signature(f, m)) return id;
        v.emplace_back(m, next_sig);
        return next_sig++;
    };
    for (Class* cls : bases_first_order(module_->classes)) {
        if (!cls || cls->abi_virtuals_built) continue;
        cls->abi_virtuals_built = true;
        const Class::Layout& l = cls->layout;
        if (!l.record.valid || l.record.vptr_offset < 0) continue;
        ::target::VirtualSet& vs = cls->abi_virtuals;
        vs.tag = cls;
        // Parallel to `RecordShape::bases`, which has no slot for an
        // unresolvable (null) base.
        for (Class* b : cls->bases) {
            if (!b) continue;
            const bool dyn = b->layout.record.valid && b->layout.record.vptr_offset >= 0;
            vs.bases.push_back(dyn ? &b->abi_virtuals : nullptr);
        }
        std::vector<Class*> ancestors;
        collect_ancestors(cls, ancestors);
        for (Function* m : cls->methods) {
            if (!m || m->owning_class != cls || !m->is_virtual) continue;
            ::target::VirtualFunctionShape fs;
            fs.is_destructor = m->is_destructor;
            fs.signature = signature_of(m);
            for (Class* a : ancestors) {
                for (std::size_t i = 0; i < a->abi_virtual_fns.size(); ++i) {
                    Function* f = a->abi_virtual_fns[i];
                    if (!matches_override(f, m)) continue;
                    ::target::VirtualFunctionShape::Overridden o;
                    o.function.set = &a->abi_virtuals;
                    o.function.index = static_cast<std::uint32_t>(i);
                    o.return_adjustment = return_needs_adjustment(
                        tg, f, m, &o.return_offset, &o.return_virtual);
                    fs.overrides.push_back(o);
                }
            }
            vs.functions.push_back(fs);
            cls->abi_virtual_fns.push_back(m);
        }
        cls->abi_vtables = tg.cxx_abi().vtable_layout(l.shape, l.record, vs);
    }
}

// #2300 T7d-1 review r1 S3, r2 R2-1 — P2741 ([dcl.pre]/12): the message's
// `M.data()` must be implicitly convertible to `const char*` and
// `M.size()` to `std::size_t`, whatever the condition. The message is the
// desugared `__cpplet_static_assert_message(M.data(), M.size())` call.
// ONE-SIDED, like every validate pass: only a PROVABLE mismatch is refused
// — a `data()` of arithmetic type, of pointer to (or array of) anything but
// `char`; a `size()` of floating or pointer type. A class operand is
// converted here through its conversion functions (`apply_user_conversion`:
// `operator const char*`, `operator size_t`), `bool` and an unscoped
// enumeration are integers, a reference to a `char` array is its array.
// What the IR cannot tell apart is let through: a pointer to `void` (it is
// also how `nullptr_t` lowers), a scoped enumeration `size()` (enumeration
// identity is erased), an operand with no type. Returns false (diagnosed)
// for a refused one.
bool Lowerer::check_static_assert_message(IrNode* msg, const Node& sa) {
    if (!msg || msg->kind != IrKind::Call || !msg->callee
        || msg->callee->name != "__cpplet_static_assert_message"
        || msg->children.size() != 2 || !msg->children[0] || !msg->children[1])
        return true;
    const auto peel = [](TypePtr t) {
        while (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t;
    };
    const TypePtr char_t = module_->types.int_t(::target::IntKind::Char);
    const TypePtr size_t_t = module_->types.int_t(module_->target.info.size_type);
    if (TypePtr dt = peel(msg->children[0]->type); dt && dt->kind == TypeKind::Struct)
        msg->children[0] = apply_user_conversion(std::move(msg->children[0]),
                                                 module_->types.pointer_to(char_t), sa);
    if (TypePtr st = peel(msg->children[1]->type); st && st->kind == TypeKind::Struct)
        msg->children[1] = apply_user_conversion(std::move(msg->children[1]), size_t_t, sa);
    const TypePtr dt = peel(msg->children[0]->type);
    const TypePtr st = peel(msg->children[1]->type);
    const auto char_elem = [&](TypePtr e) {
        return e && e->kind == TypeKind::Int && e->int_.kind == ::target::IntKind::Char;
    };
    bool data_bad = false;
    if (dt) {
        if (dt->kind == TypeKind::Int || dt->kind == TypeKind::Bool
            || dt->kind == TypeKind::Float)
            data_bad = true;
        else if (dt->kind == TypeKind::Pointer && !dt->member_of)
            data_bad = dt->pointee && dt->pointee->kind != TypeKind::Void
                       && !char_elem(dt->pointee);
        else if (dt->kind == TypeKind::Array)
            data_bad = !char_elem(dt->array.elem);
    }
    const bool size_bad = st && (st->kind == TypeKind::Float
                                 || st->kind == TypeKind::Pointer);
    if (data_bad)
        report_lowering_error(diag_loc(sa),
            "the message of a static_assert must have a data() member function "
            "returning an object convertible to `const char*` ([dcl.pre]/12); "
            "it returns `" + spell_ir_type_for_reason(dt) + "`");
    if (size_bad)
        report_lowering_error(diag_loc(sa),
            "the message of a static_assert must have a size() member function "
            "returning an object convertible to `std::size_t` ([dcl.pre]/12); "
            "it returns `" + spell_ir_type_for_reason(st) + "`");
    return !data_bad && !size_bad;
}

bool Lowerer::is_data_member_decl(const Node& n) {
    return n.kind == NodeKind::VarDecl
        || n.kind == NodeKind::FieldDecl
        || n.kind == NodeKind::BitFieldDecl;
}

// #785 — the alignment an `alignas(…)` argument asks for, 0 when it
// can't be evaluated (still dependent, a pack, an unfolded shape). The
// argument is a type-id (`alignas(double)`, `alignas(T)` after
// substitution) — its alignment — or a constant expression
// (`alignas(16)`, `alignas(alignof(T))`, `alignas(N)`).
// The strictest `alignas` requirement of one specifier, or -1 when it
// cannot be stated (no layout). THE reader is `semantics::read_alignas`
// (ast_layout.h, shared with the AST's layout description, review B2);
// this supplies the IR's answers: a type operand's alignment through the
// IR type (the one layout engine) and a constant through the IR's
// evaluator.
std::int64_t Lowerer::alignas_value(const Node& paren) {
    const std::optional<std::int64_t> v = semantics::read_alignas(
        paren,
        [&](const Node& t) -> std::int64_t {
            TypePtr ty = lower_type(t);
            flatten_for_layout(ty);
            return ty ? type_byte_align(module_->target, ty) : -1;
        },
        [&](const Node& e) -> std::optional<std::int64_t> {
            if (e.kind == NodeKind::SizeofType || e.kind == NodeKind::SizeofExpr) {
                IrNodePtr x = lower_expr(e);
                if (x && x->kind == IrKind::IntConst) return x->int_value;
                return std::nullopt;
            }
            std::unordered_map<std::string_view, std::int64_t> vars;
            std::unordered_set<const Node*> active_calls;
            const std::optional<std::int64_t> value = eval_int_constexpr(e, vars, active_calls);
            if (!value)
                note_unread_constant(e, "the operand of 'alignas' is not an integral constant expression cpplet can evaluate");
            else if ((*value < 0 || (*value & (*value - 1)) != 0) && unfoldable_bounds_reported_.insert(&e).second)
                add_error(*module_, diag_loc(e), current_fn_, "the requested alignment is not a power of two");
            return value;
        });
    return v ? *v : -1;
}

std::optional<std::int64_t> Lowerer::read_alignas_in(const Node& paren, const Scope* scope) {
    Scope* const saved = std::exchange(current_scope_, scope ? const_cast<Scope*>(scope) : current_scope_);
    const std::int64_t v = alignas_value(paren);
    current_scope_ = saved;
    return v < 0 ? std::nullopt : std::optional<std::int64_t>(v);
}

std::int64_t Lowerer::alignment_of_alias(const Node& type) {
    return semantics::alignment_of_alias(type, [this](const Node& paren, const Scope* s) { return read_alignas_in(paren, s); }).value_or(-1);
}

std::int64_t Lowerer::declared_alignment(const Node& decl) {
    const Node* n = &decl;
    std::int64_t strictest = 0;
    if (n->kind == NodeKind::VarDecl && !n->children.empty() && n->children[0]) strictest = std::max<std::int64_t>(0, alignment_of_alias(*n->children[0]));
    if (n->kind == NodeKind::VarDecl) {
        n = n->children.size() >= 2 ? n->children[1].get() : nullptr;
        while (n && n->kind == NodeKind::QualifiedName) {
            n = n->children.empty() ? nullptr : n->children.back().get();
        }
        if (!n || n->kind != NodeKind::NameRef) return strictest;
    }
    for (std::size_t k = 0; k < n->children.size(); ++k) {
        const Node* kw = n->children[k].get();
        if (kw && kw->kind == NodeKind::AttributeList) {   // of a static data member
            LayoutAttributes attributes;
            read_layout_attributes(*kw, attributes);
            for (const NodePtr& operand : attributes.aligned) strictest = std::max(strictest, alignas_value(*operand));
        }
        if (!kw || kw->kind != NodeKind::TokenKw
            || kw->keyword_id != KeywordId::Alignas) {
            continue;
        }
        const Node* arg = !kw->children.empty() ? kw->children[0].get()
                        : k + 1 < n->children.size()
                            ? n->children[k + 1].get() : nullptr;
        if (arg && (arg->kind == NodeKind::ParenExpr
                    || arg->kind == NodeKind::ParenGroup)) {
            strictest = std::max(strictest, alignas_value(*arg));
        }
    }
    return strictest;
}

// A bit-field's width as a constant, -1 when the constant evaluator
// can't reach it (dependent, or not yet folded).
std::int64_t Lowerer::bit_field_width(const Node& width) {
    if (width.kind == NodeKind::IntegerLit) return width.int_value;
    std::unordered_map<std::string_view, std::int64_t> vars;
    std::unordered_set<const Node*> active_calls;
    if (auto v = eval_int_constexpr(width, vars, active_calls)) {
        if (*v < 0 && unfoldable_bounds_reported_.insert(&width).second)
            add_error(*module_, diag_loc(width), current_fn_, "the width of a bit-field is negative");
        return *v;
    }
    note_unread_constant(width, "the width of a bit-field is not an integral constant expression cpplet can evaluate");
    return -1;
}

void Lowerer::note_unread_constant(const Node& e, const char* error, bool unless_reported) {
    if (e.is_dependent) return;
    ++unread_met_;
    if (!unfoldable_bounds_reported_.insert(&e).second) return;
    if (error) {
        Module::UntypedSite s;
        const DiagnosticLocation loc = diag_loc(e);
        s.line = loc.line;
        s.column = loc.column;
        s.tu_index = loc.tu_index;
        s.fn = current_fn_;
        s.text = error;
        s.unless_reported = unless_reported;   // "it calls a function that is not 'constexpr'" says more
        module_->deferred_error_sites.push_back(std::move(s));
    }
    // `constexpr int k = most({1, 8}); char m[k];` in a function: its variables have no place when the backend is asked.
    NodePtr expr = deep_copy(e);
    auto outer = std::exchange(il_subst_decl_, {});
    substitute_constexpr_locals(*expr);
    il_subst_decl_ = std::move(outer);
    unread_.push_back({&e, std::move(expr), current_scope_, !error});
}

void Lowerer::lower_unread_constants() {
    Scope* const scope = current_scope_;
    const bool in_static_assert = std::exchange(in_static_assert_, true);   // a constant array of a function by its object
    while (unread_lowered_ < unread_.size()) {   // lowering one may note another
        const Unread u = std::move(unread_[unread_lowered_++]);
        current_scope_ = u.scope;
        IrNodePtr value = to_rvalue(contextual_convert(to_rvalue(lower_expr(*u.expr)), BuiltinOperand::Integral,
                                                       "a constant", *u.expr));
        // A scoped enumeration does not convert to a size.
        const bool scoped = value && value->type && value->type->enum_of
            && !callable_select::is_unscoped_enumeration(value->type);
        if (u.is_enumerator || !scoped) module_->unread_constants.push_back({u.written, std::move(value)});
    }
    in_static_assert_ = in_static_assert;
    current_scope_ = scope;
}

TypePtr Lowerer::narrow_to_bit_field(TypePtr declared, const Node& width,
                                     const Node* declared_ast) {
    // Only integers carry a width worth narrowing: `bool f : 1;` is
    // already a one-bit cell, and a non-fundamental declared type is
    // not a legal bit-field type in the first place. A width the
    // constant evaluator can't reach (dependent, or not yet folded)
    // leaves the declared type alone — that is the pre-#625 behaviour
    // and the safe direction, since an over-wide field only fails to
    // truncate.
    if (!declared || declared->kind != TypeKind::Int) return declared;
    const std::int64_t bits = bit_field_width(width);
    // #2300 T3 — the declared kind's width is the TARGET's; the field's
    // own width is the bit-field type's decoration (ir.h `field_bits`),
    // so the field keeps its declared KIND (#2321: an `unsigned long :
    // 33` operand is an `unsigned long` in arithmetic, [conv.prom]/5).
    const unsigned declared_bits = int_value_bits(module_->target.info, declared);
    if (bits <= 0 || static_cast<std::uint64_t>(bits) >= declared_bits)
        return declared;
    const std::uint8_t fb = static_cast<std::uint8_t>(bits);
    // [conv.prom]/5 last sentence: a bit-field of ENUMERATION type
    // promotes as its enumeration does — its range promotion when the IR
    // type carries one, else its underlying type's promotion (/4).
    if (declared->int_.has_enum_promotion) {
        return module_->types.enum_bit_field_t(declared->int_.kind, fb,
                                               declared->int_.enum_promotion, declared->enum_of);
    }
    if (declared->enum_of || (declared_ast && enum_named_by(*declared_ast))) {
        return module_->types.enum_bit_field_t(
            declared->int_.kind, fb,
            semantics::promoted_int_kind(declared->int_.kind,
                                         module_->target.info),
            declared->enum_of);
    }
    return module_->types.bit_field_t(declared->int_.kind, fb);
}

const Node* Lowerer::find_classbody(const Node& cd) {
    for (const auto& c : cd.children) {
        if (c && c->kind == NodeKind::ClassBody) return c.get();
    }
    return nullptr;
}

void Lowerer::collect_functions(const Node& n) {
    switch (n.kind) {
        case NodeKind::Root: {
            // #1411 — track WHICH namespace the walk is inside, so a
            // free function collected here can record the scope its
            // name lives in (`Function::home_scope`).
            Scope* saved_ns = collect_ns_scope_;
            collect_ns_scope_ = &st_.root();
            for (const auto& c : n.children) {
                if (c) collect_functions(*c);
            }
            collect_ns_scope_ = saved_ns;
            return;
        }
        case NodeKind::NamespaceBody:
            for (const auto& c : n.children) {
                if (c) collect_functions(*c);
            }
            return;
        case NodeKind::NamespaceDecl: {
            // Anonymous namespaces keep the body at children[0] —
            // scan by kind (see collect_classes).
            // #1411 — the namespace's own scope is keyed on the
            // NamespaceDecl (see `collect_globals`'s note below); a
            // namespace the symbol table doesn't know keeps the
            // enclosing value rather than inventing one.
            Scope* saved_ns = collect_ns_scope_;
            if (Scope* s = st_.scope_for(&n)) collect_ns_scope_ = s;
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::NamespaceBody) {
                    collect_functions(*c);
                }
            }
            collect_ns_scope_ = saved_ns;
            return;
        }
        case NodeKind::DeclModifierList:
            if (const Node* w = wrapped_decl(n)) {
                DeclMods mods = collect_mods(n);
                if (w->kind == NodeKind::FuncDef
                    || w->kind == NodeKind::FuncDecl) {
                    collect_one_function(*w, nullptr, mods);
                    // #1302 — the same asymmetry #1292 fixed on the
                    // ClassDecl arm: this arm collected the
                    // definition but never walked its BODY, so a
                    // local class inside a `static` / `inline` /
                    // `constexpr` FREE function reached the lowerer
                    // with an empty `ctors` and `G g(21)` was
                    // aggregate-decomposed. The bare `FuncDef` arm
                    // below already walks its body.
                    collect_local_defs_in_body(*w);
                } else {
                    collect_functions(*w);
                }
            }
            return;
        case NodeKind::ClassDecl: {
            auto it = class_ast_to_ir_.find(NodeKey{&n});
            if (it == class_ast_to_ir_.end()) {
                if (ast_helpers::is_anonymous_member(n))   // #2332
                    for (const auto& c : n.children.front()->children)
                        if (c && c->kind == NodeKind::ClassDecl) collect_functions(*c);
                return;
            }
            Class* cls = it->second;
            const Node* body = find_classbody(n);
            if (!body) return;
            for (const auto& c : body->children) {
                if (!c) continue;
                if (c->kind == NodeKind::DeclModifierList) {
                    if (const Node* w = wrapped_decl(*c)) {
                        DeclMods mods = collect_mods(*c);
                        if (w->kind == NodeKind::FuncDef
                            || w->kind == NodeKind::FuncDecl) {
                            // Hidden friends: declared *inside* a
                            // class body but semantically non-
                            // member. Collect as a free function
                            // (owning_class = nullptr) so no
                            // implicit `this` parameter sneaks in
                            // and the friend doesn't show up in
                            // the class's method list.
                            collect_one_function(*w,
                                mods.is_friend ? nullptr : cls, mods);
                            collect_local_defs_in_body(*w);
                        } else if (w->kind == NodeKind::DtorDef
                                   || w->kind == NodeKind::DtorDecl) {
                            collect_one_destructor(*w, cls, mods);
                            collect_local_defs_in_body(*w);
                        } else if (w->kind == NodeKind::CtorDef
                                   || w->kind == NodeKind::CtorDecl) {
                            collect_one_constructor(*w, cls, mods);
                            collect_local_defs_in_body(*w);
                        }
                    }
                } else if (c->kind == NodeKind::FuncDef
                           || c->kind == NodeKind::FuncDecl) {
                    collect_one_function(*c, cls, {});
                    collect_local_defs_in_body(*c);
                } else if (c->kind == NodeKind::DtorDef
                           || c->kind == NodeKind::DtorDecl) {
                    collect_one_destructor(*c, cls, {});
                    collect_local_defs_in_body(*c);
                } else if (c->kind == NodeKind::CtorDef
                           || c->kind == NodeKind::CtorDecl) {
                    collect_one_constructor(*c, cls, {});
                    collect_local_defs_in_body(*c);
                } else if (c->kind == NodeKind::ClassDecl) {
                    // Nested class — recurse so its methods are
                    // collected against the nested ir::Class.
                    collect_functions(*c);
                }
            }
            // #870 — mirror of the `collect_classes` walk: pick up
            // the methods of a per-instance closure ClassDecl parked
            // as a trailing child OUTSIDE the ClassBody. The class
            // itself was collected there; without this its
            // `operator()` never gets a Function and the call lowers
            // to `Placeholder "call target unresolved"`.
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::ClassDecl) {
                    collect_functions(*c);
                }
            }
            return;
        }
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
            collect_one_function(n, nullptr, {});
            // Walk into the FuncDef body so post-instantiation
            // synth ClassDecls (e.g. per-instance pack-capture
            // closures) get their methods collected too.
            //
            // #1390 — every child, not just the last one, for the
            // same reason as the `collect_classes` FuncDef arm: the
            // synthesized closure ClassDecl is appended AFTER the
            // Block, so `children.back()` skipped the body and every
            // method of a class local to a function-template instance
            // vanished (`(Class t<char>()::S (Methods ~S))` without
            // its `w`, and `x.w()` a `Placeholder "method not
            // found"`). `default` drops every non-body child kind.
            if (n.kind == NodeKind::FuncDef) {
                for (const auto& c : n.children) {
                    if (c) collect_functions(*c);
                }
            }
            return;
        case NodeKind::CtorDef: {
            // CB-189(c) — symmetric to the FuncDef case above.
            // The CtorDef ITSELF gets collected through the
            // ClassDecl walk above; here we only need to pick up
            // synth ClassDecls dropped into its children (and
            // their methods) by
            // `synthesize_pack_capture_closures`. Walk all children
            // so trailing synth ClassDecls and the body Block both
            // contribute.
            //
            // A CtorDef whose name is a `QualifiedName` is the one
            // exception: that is an out-of-line definition, which no
            // ClassBody walk will ever reach, so it has to be
            // collected here (#548).
            collect_out_of_line_constructor(n);
            for (const auto& c : n.children) {
                if (c) collect_functions(*c);
            }
            return;
        }
        case NodeKind::OutOfLineDtorDef:
            collect_out_of_line_destructor(n);
            // The members of a class local to the body.
            for (const auto& c : n.children) {
                if (c) collect_functions(*c);
            }
            return;
        // #1292 — mirror of the same list in `collect_classes`: a
        // local class nested in an `if` / loop / `switch` / `try`
        // body is reached only if the walk descends through the
        // statement node. `default` below drops everything that is
        // not a body, so walking all children is safe.
        case NodeKind::IfStmt:
        case NodeKind::WhileStmt:
        case NodeKind::ForStmt:
        case NodeKind::RangeForStmt:
        case NodeKind::TemplateForStmt:
        case NodeKind::DoStmt:
        case NodeKind::SwitchStmt:
        case NodeKind::LabelStmt:
        case NodeKind::TryStmt:
        case NodeKind::CatchClause:
        case NodeKind::Block:
            for (const auto& c : n.children) {
                if (c) collect_functions(*c);
            }
            return;
        default:
            return;
    }
}

// #1292 — a member function / ctor / dtor DEFINED INSIDE the class
// body is collected by the `ClassDecl` arm of `collect_functions`,
// which (unlike the top-level `FuncDef` / `CtorDef` arms) never
// walked its BODY. So a local class declared inside a member
// function got its ir::Class from `collect_classes` — which does
// descend into member bodies — but none of its METHODS: the class
// reached the lowerer with an empty `ctors`, `class_has_declared_ctor`
// answered false, #1271's refusal did not fire, and `G g(21)` was
// aggregate-decomposed member-wise instead of calling the ctor.
// Only Block / ClassDecl children recurse (a trailing synthesized
// closure ClassDecl is parked as a direct child, see #870); the
// definition node itself is NOT re-collected.
void Lowerer::collect_local_defs_in_body(const Node& def) {
    for (const auto& c : def.children) {
        if (!c) continue;
        if (c->kind == NodeKind::Block || c->kind == NodeKind::ClassDecl
            || c->kind == NodeKind::TryStmt) {
            collect_functions(*c);
        }
    }
}

Lowerer::DeclMods Lowerer::collect_mods(const Node& dml) {
    DeclMods m;
    for (std::size_t k = 0; k < dml.children.size(); ++k) {
        const Node* c = dml.children[k].get();
        if (!c) continue;
        if (c->kind != NodeKind::TokenKw) continue;
        switch (c->keyword_id) {
            case KeywordId::Constexpr: m.is_constexpr = true; break;
            case KeywordId::Consteval: m.is_consteval = true; break;
            case KeywordId::Inline:    m.is_inline    = true; break;
            case KeywordId::Virtual:   m.is_virtual   = true; break;
            case KeywordId::Friend:    m.is_friend    = true; break;
            case KeywordId::Static:    m.is_static    = true; break;
            case KeywordId::Explicit:
                // #665 — C++20 conditional `explicit(cond)`. The
                // condition sits in the next child; `explicit(false)`
                // declares a NON-explicit function, so the IR flag
                // has to read it exactly like scope_builder does for
                // `Declaration::is_explicit`. A condition that
                // doesn't fold stays explicit.
                m.is_explicit = true;
                if (k + 1 < dml.children.size() && dml.children[k + 1]
                    && semantics::explicit_condition_is_false(
                           *dml.children[k + 1], module_->target.info)) {
                    m.is_explicit = false;
                }
                break;
            default: break;
        }
    }
    return m;
}

// Last non-TokenKw child of a DeclModifierList — the actual
// wrapped declaration (FuncDef / ClassDecl / etc.). ChildList
// doesn't expose reverse iterators, so scan from the back via
// index.
const Node* Lowerer::wrapped_decl(const Node& dml) {
    const std::size_t n = dml.children.size();
    for (std::size_t i = n; i > 0; --i) {
        const auto& c = dml.children[i - 1];
        if (!c) continue;
        if (c->kind != NodeKind::TokenKw) return c.get();
    }
    return nullptr;
}

namespace {

// The declarator name node of a `FuncDecl` / `FuncDef`, or null for
// any other shape. Used to reach an already-collected method's
// SOURCE spelling when the IR name alone can't tell two members
// apart.
const Node* declarator_name_of(const Function& f) {
    const Node* a = f.ast_back;
    if (!a) return nullptr;
    if (a->kind != NodeKind::FuncDecl && a->kind != NodeKind::FuncDef) {
        return nullptr;
    }
    if (a->children.size() < 2) return nullptr;
    return a->children[1].get();
}

// (#1223 r2: "do two `OperatorName`s name the same operator" is the
// shared `same_operator_name`, parser/ast.h — one predicate with
// merge_out_of_line_template_members' `same_member_name`.)
bool same_type_shape(const Node* a, const Node* b);
bool types_provably_differ(TypePtr a, TypePtr b, int depth = 0);

// Structural equality of two type subtrees by SOURCE shape — kind,
// identity fields, children. Deliberately spelling-based: it only
// has to tell apart overloads whose in-class declaration and
// out-of-line definition repeat the same parameter spellings
// (`weekday::operator[](unsigned)` vs `…(last_spec)`), not prove
// type identity — that stays the canonical speller's job.
bool same_type_shape(const Node* a, const Node* b) {
    if (!a || !b) return a == b;
    if (a->kind != b->kind
        || a->text != b->text
        || a->punct_id != b->punct_id
        || a->keyword_id != b->keyword_id
        // #909 — `long int` and `int` are ONE `BuiltinType` node apart
        // only in `type_modifiers`: the primary keyword is `Int` for
        // both (see `TypeKeywordRule`, which folds the whole keyword
        // run into one node and puts `signed`/`unsigned`/`short`/
        // `long`/`long long` in the bitmask). Without this the two
        // declarations of a type-overloaded member both matched every
        // out-of-line definition, the "more than one" guard blanked
        // the pick, and NEITHER got a body.
        // w12-r3: compared as the IDENTITY bits (`signed int` IS `int`).
        || builtin_identity_modifiers(a->keyword_id, a->type_modifiers)
               != builtin_identity_modifiers(b->keyword_id, b->type_modifiers)
        // Same omission one kind over: an array extent's identity is
        // the literal's `int_value`, not its (empty) `text`, so
        // `f(int (&)[3])` and `f(int (&)[4])` compared equal too.
        || a->int_value != b->int_value) return false;
    if (a->children.size() != b->children.size()) return false;
    for (std::size_t i = 0; i < a->children.size(); ++i) {
        if (!same_type_shape(a->children[i].get(),
                             b->children[i].get())) return false;
    }
    return true;
}

// Do two ParamLists declare the same signature, comparing each
// ParamDecl's TYPE subtree (child 0) and ignoring parameter names?
bool same_param_shapes(const Node* a, const Node* b) {
    if (!a || !b) return a == b;
    std::vector<const Node*> pa, pb;
    for (const auto& c : a->children) {
        if (c && c->kind == NodeKind::ParamDecl) pa.push_back(c.get());
    }
    for (const auto& c : b->children) {
        if (c && c->kind == NodeKind::ParamDecl) pb.push_back(c.get());
    }
    if (pa.size() != pb.size()) return false;
    for (std::size_t i = 0; i < pa.size(); ++i) {
        const Node* ta = pa[i]->children.empty()
                             ? nullptr : pa[i]->children[0].get();
        const Node* tb = pb[i]->children.empty()
                             ? nullptr : pb[i]->children[0].get();
        if (!same_type_shape(ta, tb)) return false;
    }
    return true;
}

// #1411 — is the qualifier of a QualifiedName declarator a NAMESPACE
// rather than a class? `int ns::g(A& a) { … }` — the out-of-line
// definition of a namespace-scope function — carries the same
// `QualifiedName(ns, g)` shape an out-of-line MEMBER definition does,
// and only the kind of the component before the leaf tells them apart.
// The resolver usually pins that component (`--dump-resolved-ast` shows
// `NameRef ns -> ns@1:1`), but not always: a namespace REOPENED in a
// second block — the shape every `--program` merge of two TUs that both
// include the declaring header produces — leaves the whole
// `QualifiedName` unpinned, so the fallback re-derives the kind by
// looking the qualifier path up. A qualifier that names a TYPE is never
// reported as a namespace, so the out-of-line MEMBER path below keeps
// every shape it had.
// `home` is set to the namespace's own scope when it is known — that
// is the entity's identity for `Function::home_scope`.
bool qualifier_is_namespace(const Node& qname, SymbolTable& st,
                            Scope* from, Scope** home) {
    auto take_home = [&](const Declaration* d) {
        if (home && d && d->introduced_scope) *home = d->introduced_scope;
    };
    if (qname.children.size() < 2) return false;
    const Node* q = qname.children[qname.children.size() - 2].get();
    if (!q || q->kind != NodeKind::NameRef) return false;
    if (const Declaration* d = q->resolved_decl) {
        if (d->kind == DeclKind::Namespace) { take_home(d); return true; }
        if (d->kind == DeclKind::Type) return false;
    }
    LookupRequest req;
    for (std::size_t i = 0; i + 1 < qname.children.size(); ++i) {
        const Node* c = qname.children[i].get();
        if (!c || c->kind != NodeKind::NameRef) return false;
        req.path.push_back(c->text);
    }
    if (req.path.empty()) return false;
    req.from_scope = from ? from : &st.root();
    req.tu = qname.tu_index;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any()) return false;
    bool saw_namespace = false;
    for (const Declaration* d : res.candidates) {
        if (!d) continue;
        if (d->kind == DeclKind::Type) return false;
        if (d->kind == DeclKind::Namespace) {
            saw_namespace = true;
            take_home(d);
        }
    }
    return saw_namespace;
}

}  // namespace

namespace {
struct MemberConstraint {
    bool satisfied = false;
    bool dependent = false;
    bool rejected = false;
};
MemberConstraint check_member_constraint(const Node& member, SymbolTable& st,
                                         const Scope* scope) {
    MemberConstraint result;
    for (const auto& child : member.children) {
        if (!child || child->kind != NodeKind::RequiresClause
            || child->children.empty() || !child->children[0]) continue;
        const Node& expr = *child->children[0];
        if (::tree_has_dependent_name_ref(expr)) result.dependent = true;
        else {
            ConstraintResult cr = evaluate_constraint(expr, {}, {}, st,
                scope ? scope : &st.root());
            result.rejected = !cr.satisfied;
            result.satisfied = cr.satisfied && !cr.undecided;
            result.dependent = cr.undecided;
        }
    }
    return result;
}

bool has_requires_clause(const Node& member) {
    for (const auto& child : member.children)
        if (child && child->kind == NodeKind::RequiresClause) return true;
    return false;
}

// #3333 — the constructors on the way from the inherited constructor `f` to
// the class that declares it whose class is a virtual base of the one that
// inherits it (`struct M : virtual A { using A::A; };`: A's, for M's).
std::vector<Function*> inherited_from_virtual_bases(const Function& f) {
    std::vector<Function*> out;
    for (const Function* p = &f; p->inherited_from; p = p->inherited_from) {
        const Class* const by = p->owning_class;
        Function* const from = const_cast<Function*>(p->inherited_from);
        for (std::size_t i = 0; by && i < by->bases.size(); ++i)
            if (by->bases[i] == from->owning_class
                && i < by->base_is_virtual.size() && by->base_is_virtual[i])
                out.push_back(from);
    }
    return out;
}

// The type the declaration of parameter `p` spells, as [dcl.fct]/5 reads
// it: no top-level cv, an array or a function is a pointer. Unlike the IR
// type it tells `const int&` from `int&`. False when it cannot be spelled.
bool spelled_parameter_type(const Variable& p, const target::TargetInfo& ti,
                            std::string& out) {
    const Node* t = p.ast_back && !p.ast_back->children.empty()
                        ? p.ast_back->children[0].get() : nullptr;
    for (int hop = 0; t && hop < 32; ++hop) {
        const Node* next = t->kind == NodeKind::QualifiedType && !t->children.empty()
                               ? t->children[0].get()
                               : value_category::alias_hop_through_pin(t);
        if (!next) break;
        t = next;
    }
    if (!t) return false;
    std::string prefix;
    if (t->kind == NodeKind::ReferenceType) {
        prefix = t->punct_id == PunctuatorId::LogicalAnd ? "&&" : "&";
    } else if (t->kind == NodeKind::PointerType || t->kind == NodeKind::ArrayType
               || t->kind == NodeKind::FunctionType) {
        prefix = "*";
    }
    if (!prefix.empty() && t->kind != NodeKind::FunctionType) {
        if (t->children.empty() || !t->children[0]) return false;
        t = t->children[0].get();
    }
    if (!canonical::spell(*t, canonical::registry_key(ti), out)) return false;
    out.insert(0, prefix);
    return true;
}

// Do two constructors have the same parameter types? `Unknown`: the IR
// types are the same and nothing more can be said — a spelling that cannot be
// read, one with an ellipsis, or a constructor template's specialisation whose
// parameter types are spelled the same.
enum class SameParams { No, Unknown, Yes };

SameParams same_ctor_parameters(const Function& a, const Function& b,
                                const target::TargetInfo& ti) {
    if (a.params.size() != b.params.size()) return SameParams::No;
    for (std::size_t i = 1; i < a.params.size(); ++i) {
        if (!a.params[i] || !b.params[i]
            || a.params[i]->type != b.params[i]->type)
            return SameParams::No;
    }
    const Function& da = callable_select::declared_constructor(a);
    const Function& db = callable_select::declared_constructor(b);
    if (a.params.size() == 1
        && callable_select::ctor_has_c_ellipsis(da) != callable_select::ctor_has_c_ellipsis(db))
        return SameParams::No;   // `B()` and `B(...)`
    if (callable_select::ctor_has_c_ellipsis(da)
        || callable_select::ctor_has_c_ellipsis(db))
        return SameParams::Unknown;
    SameParams out = da.is_template_instance || db.is_template_instance
        ? SameParams::Unknown : SameParams::Yes;
    for (std::size_t i = 1; i < a.params.size(); ++i) {
        std::string sa, sb;
        if (!a.params[i]->type
            || !spelled_parameter_type(*a.params[i], ti, sa)
            || !spelled_parameter_type(*b.params[i], ti, sb))
            out = SameParams::Unknown;
        else if (sa != sb)
            return SameParams::No;
    }
    return out;
}

// Which of two inherited constructors with the same parameter types
// [over.match.best]/2 prefers. `Unknown` when a constraint may decide.
enum class InheritedOrder { First, Second, Same, Neither, Unknown };

InheritedOrder order_inherited_ctors(const Class& c, const Function& a,
                                     const Function& b) {
    const Function& da = callable_select::declared_constructor(a);
    const Function& db = callable_select::declared_constructor(b);
    for (const Function* f : {&da, &db})
        if (!f->owning_class || !f->ast_back
            || !semantics::is_ctor_node(*f->ast_back)
            || has_requires_clause(*f->ast_back))
            return InheritedOrder::Unknown;
    if (&da == &db) {
        // One constructor inherited over two paths: of one subobject when
        // its class is a virtual base; else [class.inhctor.init]/2.
        const auto& vs = c.virtual_subobjects;
        return std::find(vs.begin(), vs.end(), da.owning_class) != vs.end()
                   ? InheritedOrder::Same : InheritedOrder::Neither;
    }
    // /2.7 — the constructor of the derived class.
    if (callable_select::class_is_base_of(db.owning_class, da.owning_class))
        return InheritedOrder::First;
    if (callable_select::class_is_base_of(da.owning_class, db.owning_class))
        return InheritedOrder::Second;
    return InheritedOrder::Neither;
}

// The call an inherited constructor makes for the base at a slot: to the
// constructor it stands for, or to the virtual base's own when given.
using InheritedCall = std::function<IrNodePtr(std::size_t, Function*)>;

// #2910 — [class.dtor]/4: a class may declare several PROSPECTIVE
// destructors, each with its own trailing requires-clause, and at the
// end of the class overload resolution selects the one whose
// constraints are satisfied and that is more constrained than every
// other viable one ([over.match.best.general]/2.6; [temp.constr.order]
// makes a constrained declaration more constrained than an
// unconstrained one). Only the selected one is the destructor. So
// `dtor_ast` is not selected when its own clause is false, or when it
// is unconstrained and a sibling's clause is decided true — the
// conditionally trivial `~X() requires C<T> = default;` beside
// `~X() { … }`. #3005 — of two satisfied clauses the less constrained
// one is not selected either (`~P() requires A<T>` beside `~P() requires
// AB<T>`, `AB<T> = A<T> && …`); two that neither subsumes stay as they
// are (an ambiguous selection), and a still-dependent clause (a
// template primary's own) keeps its destructor, as before.
bool prospective_destructor_selected(const Node& dtor_ast, const Class& owning,
                                     SymbolTable& st, const Scope* scope) {
    const MemberConstraint own = check_member_constraint(dtor_ast, st, scope);
    if (own.rejected) return false;
    const bool own_constrained = has_requires_clause(dtor_ast);
    if (own_constrained && (!own.satisfied || own.dependent)) return true;
    if (!owning.ast_back) return true;
    const Node* body = nullptr;
    for (const auto& c : owning.ast_back->children)
        if (c && c->kind == NodeKind::ClassBody) { body = c.get(); break; }
    if (!body) return true;
    for (const auto& c : body->children) {
        const Node* m = c.get();
        if (m && m->kind == NodeKind::DeclModifierList && !m->children.empty())
            m = m->children.back().get();
        if (!m || m == &dtor_ast
            || (m->kind != NodeKind::DtorDef && m->kind != NodeKind::DtorDecl)
            || !has_requires_clause(*m)) continue;
        const MemberConstraint other = check_member_constraint(*m, st, scope);
        if (!other.satisfied || other.dependent) continue;
        if (!own_constrained) return false;
        if (member_more_constrained(*m, dtor_ast, st,
                                    scope ? scope : &st.root())) {
            return false;
        }
    }
    return true;
}

// `Q() requires Big<T>; Q();`, `Q(const Q&) requires …; Q(const Q&);`: of two constructors with the same parameters the
// more constrained one is better for every call ([over.match.best.general]/2.6), so the other is never chosen and the
// class is made without it. `is_explicit` is asked of a DeclModifierList: an explicit one is no candidate everywhere.
template <class IsExplicit>
bool outranked_constructor(const Node& ctor, const MemberConstraint& own, bool own_explicit, const Class& owning,
                           SymbolTable& st, const IsExplicit& is_explicit) {
    if (own.dependent || !owning.ast_back) return false;
    const Node* body = nullptr;
    for (const auto& c : owning.ast_back->children)
        if (c && c->kind == NodeKind::ClassBody) { body = c.get(); break; }
    if (!body) return false;
    struct Sibling { const Node* decl; const Node* modifiers; };
    std::vector<Sibling> siblings;
    bool declared_here = false;   // not made of a constructor template
    for (const auto& c : body->children) {
        if (!c) continue;
        Sibling m{c.get(), nullptr};
        if (c->kind == NodeKind::DeclModifierList && !c->children.empty()) m = {c->children.back().get(), c.get()};
        if (!m.decl || (m.decl->kind != NodeKind::CtorDef && m.decl->kind != NodeKind::CtorDecl)) continue;
        if (m.decl == &ctor) declared_here = true;
        else if (has_requires_clause(*m.decl) && m.decl->children.size() > 1) siblings.push_back(m);
    }
    if (!declared_here) return false;
    const Node* const params = ctor.children[1].get();
    return std::any_of(siblings.begin(), siblings.end(), [&](const Sibling& m) {
        const Node* const theirs = m.decl->children[1].get();
        if (!theirs || theirs->kind != NodeKind::ParamList || theirs->children.size() != params->children.size()
            || !same_param_shapes(params, theirs)) return false;
        if (!own_explicit && m.modifiers && is_explicit(*m.modifiers)) return false;
        const Scope* const scope = st.scope_for(m.decl);
        const MemberConstraint other = check_member_constraint(*m.decl, st, scope);
        return other.satisfied && !other.dependent
            && member_more_constrained(*m.decl, ctor, st, scope ? scope : &st.root());
    });
}
} // namespace

namespace {
bool assign_param_is_self(const Variable& pv, const Class* cls);
}  // namespace

void Lowerer::note_constrained_out_assign(const Node& fn_ast, Class& owning) {
    if (fn_ast.children.size() < 3 || !fn_ast.children[2]
        || fn_ast.children[2]->kind != NodeKind::ParamList) {
        return;
    }
    const Node* only = nullptr;
    for (const auto& pd : fn_ast.children[2]->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        if (only || pd->children.empty() || !pd->children[0]) return;
        only = pd.get();
    }
    if (!only) return;
    // The same reading the synthesis gives a collected `operator=`
    // (`assign_param_is_self` over the lowered parameter type).
    Variable probe;
    probe.type = lower_param_type(*only->children[0]);
    if (!probe.type || !assign_param_is_self(probe, &owning)) return;
    if (callable_select::param_is_rvalue_ref(probe)) {
        owning.move_assign_constrained_out = true;
    } else {
        owning.copy_assign_constrained_out = true;
    }
}

void Lowerer::collect_one_function(const Node& fn_ast, Class* owning, Lowerer::DeclMods mods) {
    if (fn_ast.children.size() < 3) return;
    const Node* name_p = fn_ast.children[1].get();
    if (!name_p) return;
    // #1411 — an out-of-line definition of a NAMESPACE-scope function
    // (`namespace ns { int g(A&); }` + `int ns::g(A& a) { … }`, the
    // shape every `--program` link and every header/impl split writes)
    // reaches here with a `QualifiedName` declarator whose qualifier is
    // the NAMESPACE. The out-of-line branch below binds class members
    // only: `class_for_qualifier` found no Class, and the branch's
    // "couldn't bind" fall-through `return` dropped the definition from
    // the IR ENTIRELY — no Function, no body, no diagnostic — so the
    // call stayed pinned to the body-less declaration and the run died
    // with "function 'g' has no body". Such a definition is nothing but
    // an ordinary namespace-scope function definition written outside
    // the namespace's braces: strip the qualifier and collect it
    // exactly as an in-namespace `int g(A& a) { … }` is collected. The
    // declaration's body-less Function and this one then sit side by
    // side under the same name+signature, which is the shape
    // `prefer_definition_over_declaration` (CB-167, bind_callsites.cpp)
    // already resolves at every call site — including a call from
    // ANOTHER TU under `--program`, whose own declaration is a third
    // body-less twin.
    // #1411 — set when the declarator below is an out-of-line
    // NAMESPACE-scope definition: the entity's home is the namespace
    // the qualifier NAMES, not the scope the definition is written in.
    bool out_of_line_namespace_fn = false;
    Scope* qualified_ns_scope = nullptr;
    if (name_p->kind == NodeKind::QualifiedName
        && !name_p->children.empty()
        && name_p->children.back()
        && (name_p->children.back()->kind == NodeKind::NameRef
            || name_p->children.back()->kind == NodeKind::OperatorName)
        && qualifier_is_namespace(*name_p, st_,
                                  current_scope_ ? current_scope_
                                                 : &st_.root(),
                                  &qualified_ns_scope)) {
        name_p = name_p->children.back().get();
        out_of_line_namespace_fn = true;
    }
    const Node& name_n = *name_p;
    // #1053 — `T& C::operator=(const C&) = default;`. Unlike the ctor
    // and dtor forms, this one already FOLDS: `func-decl` claims it and
    // stamps `is_defaulted`, but it lands at namespace scope as a
    // body-less FuncDecl that nothing consumed, so the in-class
    // declaration kept no body at all and the first assignment trapped
    // with "function 'operator=' has no body". It is a DEFINITION, so
    // it takes the same bind as a body-carrying out-of-line method
    // below — it just hands the Function to the memberwise synthesis
    // instead of queueing a body.
    const bool out_of_line_defaulted =
        fn_ast.kind == NodeKind::FuncDecl && fn_ast.is_defaulted;
    // Out-of-line member definition — `int Cls::method(...) { ... }`.
    // Name parses as `QualifiedName(Cls, method)`. The in-class
    // declaration already produced a Function*; here we just
    // attach the body so the vtable / direct call paths see a
    // defined implementation rather than a pure-virtual stub.
    if (name_n.kind == NodeKind::QualifiedName
        && name_n.children.size() >= 2
        && name_n.children.back()
        // `int C::f(…)` names the member with a NameRef;
        // `C& C::operator+=(int)` with an OperatorName. Both reach the
        // in-class declaration the same way — only the comparison that
        // picks it out of the class's method list differs. #552.
        && (name_n.children.back()->kind == NodeKind::NameRef
            || name_n.children.back()->kind == NodeKind::OperatorName)
        && (out_of_line_defaulted
            || (fn_ast.children.size() >= 4
                && fn_ast.children[3]
                && fn_ast.children[3]->kind == NodeKind::Block))) {
        // Resolve the class component to a `Class*` we already built.
        // #1922 — ONE rule for every out-of-line route; see
        // `out_of_line_owner_class`. The old bare-last-component lookup
        // plus a path retry from the GLOBAL scope (`current_scope_` is
        // null at namespace scope) missed `int O::F::g()` written inside
        // `namespace n`, and the body vanished through the silent exit
        // below.
        const Node* class_n = name_n.children[name_n.children.size() - 2].get();
        Class* target_class =
            class_n ? out_of_line_owner_class(fn_ast, *class_n, &name_n)
                    : nullptr;
        if (target_class) {
            const Node& def_name = *name_n.children.back();
            const std::string_view method_name = def_name.text;
            const bool is_op = def_name.kind == NodeKind::OperatorName;
            // Pick the in-class method this definition belongs to.
            // A unique body-less name match wins outright; when the
            // name is overloaded (the two `weekday::operator[]`s),
            // fall back to comparing the declared parameter-type
            // spellings against the definition's (#561 follow-on).
            std::vector<Function*> name_hits;
            for (Function* m : target_class->methods) {
                if (m->owning_class != target_class) continue;
                if (is_op) {
                    // The IR name of an operator is a synthesised
                    // spelling, so compare the SOURCE declarators
                    // instead of re-deriving it here.
                    const Node* decl_name = declarator_name_of(*m);
                    if (!decl_name
                        || !same_operator_name(*decl_name, def_name)) {
                        continue;
                    }
                } else if (m->name != method_name) {
                    continue;
                }
                if (m->body) continue;
                name_hits.push_back(m);
            }
            // `operator SI()` in the class and `G::operator int()` name one type (#1884).
            if (const Node* const to = is_op && name_hits.empty() ? conv_target_of_operator_name(def_name) : nullptr) {
                Scope* const saved_scope = current_scope_;
                if (Scope* const s = target_class->ast_back ? st_.scope_for(target_class->ast_back) : nullptr)
                    current_scope_ = s;
                const TypePtr type = lower_type(*to);
                current_scope_ = saved_scope;
                for (Function* m : callable_select::conversion_functions_in_hierarchy(target_class))
                    if (type && m->owning_class == target_class && !m->body && m->return_type == type
                        && callable_select::declared_cv_levels(m->ret_type_ast)
                               == callable_select::declared_cv_levels(to)) name_hits.push_back(m);
            }
            Function* target_fn =
                name_hits.size() == 1 ? name_hits.front() : nullptr;
            if (name_hits.size() > 1) {
                const Node* def_params = fn_ast.children[2].get();
                // #944 — cv- and ref-qualification are part of a member
                // function's signature ([over.load]/2.1-2.2), and the
                // param-shape comparison below cannot see either. An
                // out-of-line const/non-const PAIR — `S& top();` +
                // `const S& top() const;`, the `begin()`/`end()` shape
                // of every container — declares IDENTICAL (empty)
                // parameter lists, so both candidates matched, the
                // "more than one" guard blanked the pick, and the whole
                // branch bailed through its silent fall-through:
                // NEITHER declaration ever got a body, and the first
                // call trapped with "function 'top' has no body".
                // Defining the pair INSIDE the class always worked,
                // which is why this survived.
                const bool def_is_const =
                    fn_ast.keyword_id == KeywordId::Const;
                Function::RefQualifier def_ref =
                    Function::RefQualifier::None;
                if (fn_ast.punct_id == PunctuatorId::Amp) {
                    def_ref = Function::RefQualifier::Lvalue;
                } else if (fn_ast.punct_id == PunctuatorId::LogicalAnd) {
                    def_ref = Function::RefQualifier::Rvalue;
                }
                const auto qualified_alike = [&](const Function& m) {
                    return m.is_const_method == def_is_const && m.ref_qualifier == def_ref
                        && (m.ast_back && m.ast_back->is_volatile_method) == fn_ast.is_volatile_method;
                };
                for (Function* m : name_hits) {
                    if (!qualified_alike(*m)) continue;
                    const Node* a = m->ast_back;
                    const Node* mp =
                        (a && a->children.size() >= 3)
                            ? a->children[2].get() : nullptr;
                    if (!same_param_shapes(mp, def_params)) continue;
                    if (target_fn) { target_fn = nullptr; break; }
                    target_fn = m;
                }
                // #1922 — the spelling comparison cannot see `f(I)` (a
                // class-scope `using I = int;`) and `S::f(int)` as the
                // same signature; the lowered types can. Asked only
                // when the spellings did not decide, among the
                // candidates the cv / ref qualifiers admit.
                if (!target_fn) {
                    std::vector<Function*> quals_ok;
                    for (Function* m : name_hits) {
                        if (qualified_alike(*m)) quals_ok.push_back(m);
                    }
                    std::vector<const Node*> dps;
                    if (def_params) {
                        for (const auto& pd : def_params->children) {
                            if (pd && pd->kind == NodeKind::ParamDecl) {
                                dps.push_back(pd.get());
                            }
                        }
                    }
                    target_fn = pick_out_of_line_by_param_types(
                        target_class, quals_ok, dps);
                }
            }
            // #1936 — one member of the name is not yet the one that is defined.
            if (target_fn && out_of_line_signature(target_class, *target_fn, fn_ast) == SameMember::No) target_fn = nullptr;
            if (target_fn && report_second_definition(target_class, *target_fn, fn_ast)) return;
            // [dcl.fct]/9: one function has one return type.
            if (target_fn && !is_op && target_fn->ret_type_ast && !fn_ast.children.empty() && fn_ast.children[0]) {
                Scope* const saved_scope = current_scope_;
                if (Scope* const s = target_class->ast_back ? st_.scope_for(target_class->ast_back) : nullptr)
                    current_scope_ = s;
                const TypePtr returned = lower_type(*fn_ast.children[0]);
                current_scope_ = saved_scope;
                if (types_provably_differ(returned, target_fn->return_type)) {
                    report_lowering_error(diag_loc(fn_ast), "'" + std::string(target_class->name) + "::"
                        + std::string(method_name) + "' is defined with another return type than the class declares");
                    return;
                }
            }
            if (target_fn) {
                fn_ast_to_ir_.emplace(NodeKey{&fn_ast}, target_fn);
                if (out_of_line_defaulted) {
                    // #1053 — there is no body to lower; the ONE
                    // memberwise synthesis fills it, keyed on
                    // `callable_select::is_explicitly_defaulted`. No
                    // `has_pending_definition` here either — see
                    // `collect_out_of_line_constructor`.
                    target_fn->defaulted_out_of_line = true;
                    return;
                }
                // #2075 — the method IS defined; its body is merely
                // queued. Said exactly as #928 says it for an
                // out-of-line constructor: a callability question asked
                // before the queue reaches this job (the memberwise
                // assignment synthesis' `find_own_assign` runs right
                // after collection) must not read the in-class
                // `FuncDecl` as declared-only — it silently dropped
                // `Box& Box::operator=(const Box&)` from `struct W {
                // Box b; }`'s copy assignment, which then bit-copied
                // the owning pointer.
                target_fn->has_pending_definition = true;
                target_fn->out_of_line_definition = &fn_ast;
                pending_bodies_.push_back(
                    {target_fn, &fn_ast, target_class});
                return;
            }
        }
        // #1922 — a definition that binds to no declaration must never
        // vanish silently: the body is dropped and the first call traps
        // `function has no body` far from here (or, for a member nothing
        // calls, the program is accepted with a definition that names
        // nothing, which [dcl.meaning]/1 makes ill-formed).
        if (out_of_line_unbound_is_ill_formed(name_n, target_class)
            || out_of_line_matches_no_declaration(target_class, fn_ast, name_n)) {
            report_unbound_out_of_line(fn_ast, name_n, target_class);
        }
        return;
    }
    std::string_view fn_name;
    // Member-template instance: the instantiator rewrites the
    // FuncDef name to a flat NameRef carrying the mangled
    // canonical name (e.g. `C::mul<int>`). The original
    // out-of-line branch above wants a `QualifiedName` shape —
    // instances don't fit that, so handle them here by parsing
    // the `ClassName::` prefix out of the name and routing to
    // the same per-class collection path the in-line member
    // walk uses. Without this the instance Function gets no
    // `owning_class` set; later member-call lowering can't find
    // it via `find_method` on the class.
    if (!owning && name_n.kind == NodeKind::NameRef) {
        // Member-template instance: the instantiator rewrites the
        // FuncDef name to a flat NameRef carrying the mangled
        // canonical name (e.g. `C::mul<int>`). Parse the
        // `ClassName::` prefix and route to the per-class
        // collection path so the method gets `owning_class` set
        // and a synthesised `this` parameter.
        //
        // Restrictions:
        //   - class prefix must be a BARE name (no `<…>`) — the
        //     instantiator canonicalises templated-class member
        //     instances with the primary's bare name even when
        //     the receiver is a specialisation
        //     (`probe::operator()<int,int>` for `probe<void>`),
        //     so attaching the method there would put it on
        //     the wrong IR class.
        //   - the looked-up class must be non-template — same
        //     reason.
        //   - the class must already have a same-named method
        //     registered (the in-class template). When it does
        //     this confirms the in-class shape exists; we then
        //     skip attaching a second copy (the call path in
        //     lower_call_expr finds the existing template
        //     method, then upgrades to the instance via
        //     `method_ast.resolved_decl`'s `fn_ast_to_ir_` hit).
        //   - the method-name part of the mangled instance
        //     name (`mul<int>`) has the `<…>` stripped to find
        //     the source name (`mul`).
        auto pos = name_n.text.find("::");
        if (pos != std::string_view::npos
            && name_n.text.substr(0, pos).find('<')
                 == std::string_view::npos) {
            std::string_view class_part = name_n.text.substr(0, pos);
            std::string_view method_part = name_n.text.substr(pos + 2);
            LookupRequest cr;
            cr.path = {class_part};
            cr.from_scope = current_scope_
                ? current_scope_ : &st_.root();
            cr.kind = LookupKind::Ordinary;
            LookupResult cres = lookup(st_, cr);
            Class* mclass = nullptr;
            if (cres.found_any() && !cres.is_ambiguous
                && cres.candidates.size() == 1) {
                const Declaration* cd = cres.candidates.front();
                if (cd->kind == DeclKind::Type
                    && !cd->is_template
                    && cd->ast_node) {
                    auto it = class_ast_to_ir_.find(NodeKey{cd->ast_node});
                    if (it != class_ast_to_ir_.end()) mclass = it->second;
                }
            }
            if (mclass) {
                const_cast<Node&>(name_n).text = method_part;
                // CB-161 — when this instance came from a member
                // template, the modifier list (`static`, `constexpr`,
                // etc.) lives on the original template declaration
                // inside the class body, not on the substituted
                // FuncDef. Walk the class body for a TemplateDecl
                // wrapping a same-named method and lift its mods so
                // the instance's `static`-ness survives. Without
                // this, `Cls::make<T>` declared `static` ends up
                // with an implicit `this` param and call-side args
                // shift by one.
                if (mclass->ast_back) {
                    std::string_view base_name = method_part;
                    auto lt = base_name.find('<');
                    if (lt != std::string_view::npos) {
                        base_name = base_name.substr(0, lt);
                    }
                    const Node* class_body = nullptr;
                    for (const auto& bc : mclass->ast_back->children) {
                        if (bc && bc->kind == NodeKind::ClassBody) {
                            class_body = bc.get(); break;
                        }
                    }
                    auto wrapped_name = [](const Node& fn) -> std::string_view {
                        if ((fn.kind == NodeKind::FuncDef
                              || fn.kind == NodeKind::FuncDecl)
                            && fn.children.size() >= 2
                            && fn.children[1]
                            && fn.children[1]->kind == NodeKind::NameRef) {
                            return fn.children[1]->text;
                        }
                        return {};
                    };
                    if (class_body) {
                        for (const auto& mc : class_body->children) {
                            if (!mc || mc->kind != NodeKind::TemplateDecl) continue;
                            // TemplateDecl wraps FuncDef or
                            // DeclModifierList(FuncDef).
                            const Node* w = nullptr;
                            DeclMods tpl_mods{};
                            for (const auto& tc : mc->children) {
                                if (!tc) continue;
                                if (tc->kind == NodeKind::FuncDef
                                    || tc->kind == NodeKind::FuncDecl) {
                                    w = tc.get(); break;
                                }
                                if (tc->kind == NodeKind::DeclModifierList) {
                                    tpl_mods = collect_mods(*tc);
                                    if (const Node* iw = wrapped_decl(*tc)) {
                                        if (iw->kind == NodeKind::FuncDef
                                            || iw->kind == NodeKind::FuncDecl) {
                                            w = iw;
                                        }
                                    }
                                    break;
                                }
                            }
                            if (w && wrapped_name(*w) == base_name) {
                                // Found the source template. Lift
                                // static / constexpr / inline /
                                // virtual / consteval so the instance
                                // matches the user's declared spec.
                                if (!mods.is_static)    mods.is_static    = tpl_mods.is_static;
                                if (!mods.is_constexpr) mods.is_constexpr = tpl_mods.is_constexpr;
                                if (!mods.is_consteval) mods.is_consteval = tpl_mods.is_consteval;
                                if (!mods.is_inline)    mods.is_inline    = tpl_mods.is_inline;
                                if (!mods.is_virtual)   mods.is_virtual   = tpl_mods.is_virtual;
                                break;
                            }
                        }
                    }
                }
                collect_one_function(fn_ast, mclass, mods);
                return;
            }
        }
        fn_name = name_n.text;
    } else if (name_n.kind == NodeKind::NameRef) {
        fn_name = name_n.text;
    } else if (name_n.kind == NodeKind::OperatorName) {
        // Synthesise a stable spelling for the IR — backends use
        // this only as a debug / dispatch handle, not for source
        // lookup. Covers the comparison operators that get
        // auto-derived from a defaulted `<=>` plus the spaceship
        // itself; other operators fall through and remain
        // unlowered until a real need arises.
        std::string buf = "operator";
        // #689 — `operator new` / `operator delete` are ALLOCATION
        // functions, not conversions. The parser marks them with
        // `keyword_id` (New / Delete) and additionally sets
        // `punct_id = LeftBracket` for the array forms, so without
        // this both `operator new[]` and `operator delete[]` would
        // be spelled `operator[]` by the switch, and the scalar
        // forms would fall into the conversion-operator default and
        // be named after their RETURN type (`operator void`). Spell
        // them the way `scope_builder` does.
        if (name_n.keyword_id == KeywordId::New
            || name_n.keyword_id == KeywordId::Delete) {
            buf += (name_n.keyword_id == KeywordId::New)
                       ? " new" : " delete";
            if (name_n.punct_id == PunctuatorId::LeftBracket) {
                buf += "[]";
            }
        } else if (name_n.keyword_id == KeywordId::CoAwait) {
            buf += " co_await";  // #775, as `scope_builder` spells it
        } else switch (name_n.punct_id) {
            case PunctuatorId::Less:         buf += "<";   break;
            case PunctuatorId::LessEqual:    buf += "<=";  break;
            case PunctuatorId::Greater:      buf += ">";   break;
            case PunctuatorId::GreaterEqual: buf += ">=";  break;
            case PunctuatorId::Equal:        buf += "==";  break;
            case PunctuatorId::NotEqual:     buf += "!=";  break;
            case PunctuatorId::Spaceship:    buf += "<=>"; break;
            case PunctuatorId::Star:         buf += "*";   break;
            case PunctuatorId::PlusPlus:     buf += "++";  break;
            case PunctuatorId::MinusMinus:   buf += "--";  break;
            case PunctuatorId::Plus:         buf += "+";   break;
            case PunctuatorId::Minus:        buf += "-";   break;
            case PunctuatorId::Slash:        buf += "/";   break;
            case PunctuatorId::Percent:      buf += "%";   break;
            case PunctuatorId::Amp:          buf += "&";   break;
            case PunctuatorId::Pipe:         buf += "|";   break;
            case PunctuatorId::Caret:        buf += "^";   break;
            case PunctuatorId::LeftShift:    buf += "<<";  break;
            case PunctuatorId::RightShift:   buf += ">>";  break;
            case PunctuatorId::LogicalAnd:   buf += "&&";  break;
            case PunctuatorId::LogicalOr:    buf += "||";  break;
            case PunctuatorId::Assign:       buf += "=";   break;
            case PunctuatorId::PlusAssign:   buf += "+=";  break;
            case PunctuatorId::MinusAssign:  buf += "-=";  break;
            case PunctuatorId::StarAssign:   buf += "*=";  break;
            case PunctuatorId::SlashAssign:  buf += "/=";  break;
            case PunctuatorId::PercentAssign: buf += "%="; break;
            case PunctuatorId::AmpAssign:    buf += "&=";  break;
            case PunctuatorId::PipeAssign:   buf += "|=";  break;
            case PunctuatorId::CaretAssign:  buf += "^=";  break;
            case PunctuatorId::LeftShiftAssign:  buf += "<<="; break;
            case PunctuatorId::RightShiftAssign: buf += ">>="; break;
            case PunctuatorId::Arrow:        buf += "->";  break;
            case PunctuatorId::ArrowStar:    buf += "->*"; break;
            case PunctuatorId::DotStar:      buf += ".*";  break;
            case PunctuatorId::LogicalNot:   buf += "!";   break;
            case PunctuatorId::Tilde:        buf += "~";   break;
            case PunctuatorId::Comma:        buf += ",";   break;
            case PunctuatorId::LeftParen:    buf += "()";  break;
            case PunctuatorId::LeftBracket:  buf += "[]";  break;
            default:
                // Literal operator (`operator""_kg`) — the parser
                // marks it by stashing the suffix in `ud_suffix` and
                // leaving `punct_id` invalid, which lands it here.
                // The conversion-operator spelling below gives up
                // (`return`, i.e. the function is never collected at
                // all) when the return type is neither a BuiltinType
                // nor a bare NameRef; every literal operator in
                // std/chrono returns a `chrono::day`-style
                // QualifiedName, so the whole `chrono_literals` set
                // was silently missing from the IR. Spell it the way
                // `scope_builder` does (#498).
                if (!name_n.ud_suffix.empty()) {
                    buf += "\"\"";
                    buf.append(name_n.ud_suffix.data(),
                                name_n.ud_suffix.size());
                    break;
                }
                // A conversion function. Its name is the OperatorName's
                // one child spelled through the SHARED speller — what
                // `scope_builder` keys the symbol table on, so the IR
                // handle and the source key agree by construction
                // (#814 / #498: a target none of the old local arms
                // could spell dropped the whole function from the IR).
                // #1223 r2 — that child is the ONLY encoding now: the
                // flat `keyword_id` / `text` form, and with it the
                // local `spell_builtin` twin that dropped the type
                // modifiers (`operator int` + `operator unsigned long`
                // collected as two methods named `operator int`), is
                // gone. An instance's `operator T()` spells `operator
                // int` from the name itself, because the child is
                // substituted with the rest of the member — the reason
                // this arm used to read the RETURN type (CB-101 /
                // CB-54) instead.
                // #1223 r3 — a refusal is LOUD: every conversion
                // function's name comes through this one line now, and
                // a silent `return;` here dropped the WHOLE member from
                // the class (`operator auto()` in r2: the source's
                // bitwise image then landed in the destination slot).
                // `scope_builder` refuses the same node through the
                // same speller, so this is the one place both are seen.
                if (const Node* cv =
                        conv_target_of_operator_name(name_n)) {
                    buf += " ";
                    if (!spell_conversion_target(*cv, buf)) {
                        std::string msg =
                            "unsupported conversion-type-id: the "
                            "conversion function";
                        if (owning) {
                            msg += " of '";
                            msg.append(owning->name.data(),
                                       owning->name.size());
                            msg += "'";
                        }
                        msg += " cannot be named, so it is not collected";
                        diag_.error(diag_loc(name_n), std::move(msg));
                        return;
                    }
                    break;
                }
                return;
        }
        fn_name = st_.intern(buf);
    } else {
        return;
    }

    // Use the function's enclosing scope for the return- and
    // param-type lookups. Class methods historically ran through
    // here with a stale `current_scope_` and got away with it
    // because lookup walks the chain — but a friend function
    // rerouted to the enclosing namespace lives outside the
    // class scope, so without resetting we'd start the lookup
    // from the wrong place and miss the friend's parameter type.
    Scope* saved_scope = current_scope_;
    if (Scope* fn_scope = st_.scope_for(&fn_ast)) {
        current_scope_ = fn_scope;
    } else if (owning && owning->ast_back) {
        // A body-LESS member declaration (`P& operator=(const P&)
        // = default;`, an in-class declaration defined out of line)
        // introduces no function scope, so the line above leaves
        // `current_scope_` wherever the collect walk left it — the
        // global root. `resolve_class_decl`'s scope walk then never
        // reaches a class living in a namespace and both the return
        // and the param types lower to `?`; the callsite in turn
        // can't tell the param is a reference and passes an rvalue
        // by value ("use of uninitialised reference"). Anchor at the
        // owning class's scope, exactly as the ctor path below does
        // for the same reason (CB-214).
        if (Scope* cs = st_.scope_for(owning->ast_back)) {
            current_scope_ = cs;
        }
    }

    const MemberConstraint requirement =
        check_member_constraint(fn_ast, st_, current_scope_);
    if (requirement.rejected) {
        // #2906 — a constrained-out copy / move assignment operator is
        // never a candidate, yet it is still USER-DECLARED: record which
        // one on the class, for the special-member synthesis and the
        // assignment's selection (`Class::copy_assign_constrained_out`).
        if (owning && fn_name == "operator=")
            note_constrained_out_assign(fn_ast, *owning);
        current_scope_ = saved_scope;
        return;
    }

    auto fn = std::make_unique<Function>();
    fn->name = fn_name;
    // #1411 — a FREE function's identity is its name PLUS the namespace
    // that name lives in. For an out-of-line definition that is the
    // namespace the qualifier named (the definition is written outside
    // its braces); otherwise it is the namespace the collect walk is
    // inside. Members leave it null: `owning_class` discriminates them
    // already, and a function collected outside the namespace walk
    // (a template instance, a synthesised member) leaves it null too,
    // which every consumer reads as "not known".
    // #2887 — set when this node has no Declaration of its own in its
    // home namespace: a BLOCK-scope declaration (`int f(int = 42);` in
    // a body, filed in the block's scope) or a qualified out-of-line
    // definition. Either redeclares a prior declaration of that
    // namespace and takes its language linkage (below).
    bool declared_elsewhere = false;
    if (!owning) {
        fn->home_scope = out_of_line_namespace_fn ? qualified_ns_scope
                                                  : collect_ns_scope_;
        // #1734 — [dcl.link]/6: an external C-linkage function is ONE
        // entity across namespaces; `same_signature` reads this bit.
        // The Declaration is the one scope_builder filed for this very
        // node in the home scope (an unmatched node stays C++: the
        // pre-#1734 identity).
        declared_elsewhere = true;
        if (const Scope* home = fn->home_scope) {
            if (const auto* same = home->find_direct(fn_name)) {
                for (const Declaration* d : *same) {
                    if (d && d->ast_node == &fn_ast) {
                        fn->c_language_linkage = external_c_function(d);
                        declared_elsewhere = false;
                        break;
                    }
                }
            }
        }
    }
    fn->constraint_satisfied = requirement.satisfied;
    fn->constraint_dependent = requirement.dependent;
    fn->return_type = lower_type(*fn_ast.children[0]);
    // #1283 C2 (b) — keep the node the return type came from: the
    // `Returns` declaration route reads "is this a reference?" off it,
    // not off `return_type`, which is null for a reference whose
    // pointee did not lower.
    fn->ret_type_ast = fn_ast.children[0].get();
    fn->is_constexpr = mods.is_constexpr;
    fn->is_consteval = mods.is_consteval;
    // A specialisation of a `constexpr` / `consteval` function template
    // (the instantiator stamps its Declaration; the tree carries no
    // modifier list, so `mods` is empty for it).
    if (const Declaration* inst_d = instance_decl_of(fn_ast)) {
        if (inst_d->is_constexpr) fn->is_constexpr = true;
        if (inst_d->is_consteval) fn->is_consteval = true;
        // #2129: the instance tree also loses the source `static`
        // modifier. Keep this property even when collection leaves
        // the function free-shaped, so an object-form call does not
        // prepend a receiver to its written arguments.
        if (inst_d->specialization_of
            && inst_d->specialization_of->is_static_member) {
            mods.is_static = true;
        }
    }
    if (owning && ast_helpers::is_static_without_the_keyword(fn_ast)) mods.is_static = true;
    fn->is_inline    = mods.is_inline;
    fn->is_virtual   = mods.is_virtual;
    fn->is_explicit  = mods.is_explicit;
    fn->is_noexcept  = function_is_nothrow(fn_ast, st_, current_scope_);
    // Trailing `const` on a member function lands on the FuncDef's
    // `keyword_id`. We only treat methods (owning != null) as
    // const-qualifiable; the flag picks the right overload at
    // member-lookup time when both `T foo()` and `T foo() const`
    // are declared (the `begin()` / `end()` pair on std
    // containers is the canonical case).
    fn->is_const_method =
        owning != nullptr && fn_ast.keyword_id == KeywordId::Const;
    // Ref-qualifier (`&` / `&&`) recorded on the FuncDef's punct_id
    // by the parser. Drives value-category-aware overload selection
    // at the call site. CB-162.
    if (owning != nullptr) {
        if (fn_ast.punct_id == PunctuatorId::Amp) {
            fn->ref_qualifier = Function::RefQualifier::Lvalue;
        } else if (fn_ast.punct_id == PunctuatorId::LogicalAnd) {
            fn->ref_qualifier = Function::RefQualifier::Rvalue;
        }
    }
    fn->start_loc = fn_ast.start_loc;
    fn->ast_back = &fn_ast;
    fn->owning_class = owning;

    // Methods get a synthetic `this` first parameter of type
    // `Pointer(Struct(C))`. The body lowering wires it up so
    // unqualified field references desugar into FieldAccess on
    // Deref(VarRef(this)).  `static` member functions are the
    // exception — they take no implicit `this`, mirroring
    // [class.static.mfct]/2.
    fn->is_static = mods.is_static;
    if (owning && !mods.is_static) {
        auto this_var = std::make_unique<Variable>();
        this_var->name = st_.intern("this");
        this_var->type = module_->types.pointer_to(
            module_->types.struct_of(owning));
        this_var->start_loc = fn_ast.start_loc;
        this_var->ast_back = &fn_ast;
        fn->params.push_back(std::move(this_var));
    }

    const Node& params_n = *fn_ast.children[2];
    if (params_n.kind == NodeKind::ParamList) {
        for (const auto& pd_ptr : params_n.children) {
            if (!pd_ptr || pd_ptr->kind != NodeKind::ParamDecl) continue;
            const Node& pd = *pd_ptr;
            // Unnamed parameter — `(int, strong_ordering v)` style.
            // ParamDecl has only the type child; create an IR slot
            // anyway so the caller's positional args line up with
            // the callee's declared types. CB-58 follow-on: dropping
            // unnamed params shifted the named-param slot index,
            // and a friend `operator>(int, strong_ordering v)` body
            // saw `v` bound to the call's first (`int`) argument
            // — `v.value` then failed at IR time with "member-
            // access on non-class type".
            if (pd.children.empty()) continue;
            auto v = std::make_unique<Variable>();
            if (pd.children.size() >= 2
                && pd.children[1]
                && pd.children[1]->kind == NodeKind::NameRef) {
                v->name = pd.children[1]->text;
            } else {
                v->name = std::string_view{};
            }
            v->type = lower_param_type(*pd.children[0]);
            v->start_loc = pd.start_loc;
            v->ast_back = &pd;
            param_decl_map_.emplace(NodeKey{&pd}, v.get());
            fn->params.push_back(std::move(v));
        }
    }

    // #1734 — a QUALIFIED out-of-line definition (`int a::cg() {…}`)
    // binds to no Declaration of its own, so the stamp above never
    // matched it. [dcl.link]/5: it redeclares the earlier declaration
    // of its namespace with the same signature and takes that
    // declaration's language linkage.
    // #2887 — so does a BLOCK-scope declaration (`int main() { int
    // f(int x = 42); … }` after `extern "C" int f(int);`): it declares
    // the entity of the prior declaration of its innermost enclosing
    // namespace ([basic.link]/6) and keeps that declaration's C
    // linkage ([dcl.link]/5), so a definition of `f` in another
    // namespace is its body. Only a declaration collected BEFORE it
    // (`fn_ast_to_ir_`) is a candidate, i.e. a prior one.
    if (!owning && (out_of_line_namespace_fn || declared_elsewhere)
        && !fn->c_language_linkage && fn->home_scope) {
        if (const auto* same = fn->home_scope->find_direct(fn_name)) {
            for (const Declaration* d : *same) {
                if (!d || !d->ast_node || !external_c_function(d)) continue;
                auto it = fn_ast_to_ir_.find(NodeKey{d->ast_node});
                if (it == fn_ast_to_ir_.end() || !it->second) continue;
                if (callable_select::same_signature(*it->second, *fn)) {
                    fn->c_language_linkage = true;
                    break;
                }
            }
        }
    }
    fn_ast_to_ir_.emplace(NodeKey{&fn_ast}, fn.get());
    pending_bodies_.push_back({fn.get(), &fn_ast, owning});
    if (owning) owning->methods.push_back(fn.get());
    module_->functions.push_back(std::move(fn));
    current_scope_ = saved_scope;
}

// Destructors don't go through ParamList — `DtorDef` is
// `(NameRef, Block)`, `DtorDecl` is `(NameRef)`. We synthesise a
// void-returning Function with the implicit `this` parameter and
// mark `is_destructor` so override matching can pair `~Base` with
// `~Derived` despite their differing names. No invocation site
// exists yet (RAII is Phase 5+); this purely wires the vtable
// annotation for `virtual ~T()`.
// Constructor: emit an IR Function with implicit `this` first
// param and the ctor's source params after. Body lowering picks
// up the MemInitList + Block via `lower_bodies` (CtorDef shape
// handled in the function-body dispatcher there). No `this`
// synth is needed for the source — the existing
// `seed_param_var_map` walk for FuncDef indexes user params at
// offset 1 already.
void Lowerer::collect_one_constructor(const Node& ctor_ast, Class* owning,
                              DeclMods mods) {
    if (!owning) return;
    if (ctor_ast.children.size() < 2) return;
    const Node& params_n = *ctor_ast.children[1];
    if (params_n.kind != NodeKind::ParamList) return;

    const MemberConstraint requirement = check_member_constraint(
        ctor_ast, st_, st_.scope_for(&ctor_ast));
    if (requirement.rejected) {
        owning->has_unsatisfied_constructor = true;
        return;
    }
    if (outranked_constructor(ctor_ast, requirement, mods.is_explicit, *owning, st_,
                              [&](const Node& modifiers) { return collect_mods(modifiers).is_explicit; })) return;

    auto fn = std::make_unique<Function>();
    // Use just the class's bare name — IR dump prefixes the
    // owning-class name when present, yielding `ClassName::
    // ClassName` in printouts. Method-list lookups distinguish
    // ctor from regular methods via `is_constructor`.
    // #1037 — `Class::name` is the QUALIFIED registry key since A6, so
    // the "bare name" this always meant is now its leaf.
    fn->name = owning->leaf;
    fn->return_type = module_->types.void_t();
    fn->is_constexpr = mods.is_constexpr;
    fn->is_consteval = mods.is_consteval;
    // A specialisation of a `constexpr` constructor TEMPLATE: same
    // route as `collect_one_function` (the instance tree carries no
    // modifier list; the instantiator stamped its Declaration).
    if (const Declaration* inst_d = instance_decl_of(ctor_ast)) {
        if (inst_d->is_constexpr) fn->is_constexpr = true;
        if (inst_d->is_consteval) fn->is_consteval = true;
    }
    fn->is_inline    = mods.is_inline;
    fn->is_noexcept  = function_is_nothrow(ctor_ast, st_, current_scope_);
    fn->is_explicit  = mods.is_explicit;
    fn->constraint_satisfied = requirement.satisfied;
    fn->constraint_dependent = requirement.dependent;
    fn->is_constructor = true;
    fn->start_loc = ctor_ast.start_loc;
    fn->ast_back = &ctor_ast;
    fn->owning_class = owning;

    // Synth `this` param.
    auto this_var = std::make_unique<Variable>();
    this_var->name = st_.intern("this");
    this_var->type = module_->types.pointer_to(
        module_->types.struct_of(owning));
    this_var->start_loc = ctor_ast.start_loc;
    this_var->ast_back = &ctor_ast;
    fn->params.push_back(std::move(this_var));

    // CB-214 step 3: anchor `current_scope_` at the owning
    // class scope before lowering param types, the same way
    // `collect_one_function` does (~line 861). Without this,
    // a param shape like `Parent& parent` where `Parent` is
    // a class-scope `using`-alias lowers with current_scope_
    // pointing at whatever the caller left set — typically the
    // outer namespace scope, from which the alias isn't
    // reachable. Field lowering already anchors at the class
    // (`flatten_class_fields` ~line 204); ctor params went
    // through stale `current_scope_` and produced
    // `(Reference ?)` for `Parent& parent` after CB-214 step 3
    // wired the substituted body's typedef target to a
    // concrete TID.
    Scope* saved_ctor_scope = current_scope_;
    if (owning && owning->ast_back) {
        if (Scope* cs = st_.scope_for(owning->ast_back)) {
            current_scope_ = cs;
        }
    }
    // Source params.
    for (const auto& pd : params_n.children) {
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        if (pd->children.empty()) continue;
        auto pv = std::make_unique<Variable>();
        pv->type = lower_param_type(*pd->children[0]);
        pv->start_loc = pd->start_loc;
        pv->ast_back = pd.get();
        if (pd->children.size() >= 2 && pd->children[1]
            && pd->children[1]->kind == NodeKind::NameRef) {
            pv->name = pd->children[1]->text;
        }
        fn->params.push_back(std::move(pv));
    }
    current_scope_ = saved_ctor_scope;

    // Synthesize the `__most_derived` local — used by the
    // prologue's virtual-base-init guard. Only ctors of classes
    // with bases or transitive virtual subobjects need it, but
    // adding it unconditionally keeps the call-site code uniform
    // (tree-interp's frame setup binds it from the Call's flag).
    {
        auto md = std::make_unique<Variable>();
        md->name = st_.intern("__most_derived");
        md->type = module_->types.bool_t();
        md->start_loc = ctor_ast.start_loc;
        md->ast_back = &ctor_ast;
        fn->most_derived_local = md.get();
        fn->locals.push_back(std::move(md));
    }

    fn_ast_to_ir_.emplace(NodeKey{&ctor_ast}, fn.get());
    if (ctor_ast.kind == NodeKind::CtorDef) {
        pending_bodies_.push_back({fn.get(), &ctor_ast, owning});
    }
    owning->methods.push_back(fn.get());
    module_->functions.push_back(std::move(fn));
}

void Lowerer::collect_one_destructor(const Node& dtor_ast, Class* owning,
                            DeclMods mods) {
    if (!owning) return;
    if (dtor_ast.children.empty()) return;
    // #2910 — only the SELECTED prospective destructor is the class's
    // destructor; the others are neither called nor lowered.
    {
        const Scope* scope = st_.scope_for(&dtor_ast);
        if (!scope && owning->ast_back) scope = st_.scope_for(owning->ast_back);
        if (!prospective_destructor_selected(dtor_ast, *owning, st_,
                                             scope ? scope : current_scope_))
            return;
    }

    auto fn = std::make_unique<Function>();
    // Use `~ClassName` as the synthetic name so dumps stay
    // readable and inherited-method lists distinguish base vs
    // derived dtors before the override-match step folds them.
    // #1037 — the LEAF of the (now qualified) class name: the dump
    // already prefixes the owning class, and `p->~T()` looks the
    // destructor up under the bare spelling the source wrote.
    std::string buf = "~";
    buf.append(owning->leaf);
    fn->name = st_.intern(buf);
    fn->return_type = module_->types.void_t();
    fn->is_constexpr = mods.is_constexpr;
    fn->is_consteval = mods.is_consteval;
    fn->is_inline    = mods.is_inline;
    fn->is_virtual   = mods.is_virtual;
    fn->is_noexcept  = function_is_nothrow(dtor_ast, st_, current_scope_);
    fn->noexcept_unwritten = !semantics::exception_spec_of(dtor_ast)
                             && !dtor_ast.is_noexcept;   // #2633
    fn->is_destructor = true;
    fn->start_loc = dtor_ast.start_loc;
    fn->ast_back = &dtor_ast;
    fn->owning_class = owning;

    auto this_var = std::make_unique<Variable>();
    this_var->name = st_.intern("this");
    this_var->type = module_->types.pointer_to(
        module_->types.struct_of(owning));
    this_var->start_loc = dtor_ast.start_loc;
    this_var->ast_back = &dtor_ast;
    fn->params.push_back(std::move(this_var));

    fn_ast_to_ir_.emplace(NodeKey{&dtor_ast}, fn.get());
    // Schedule body lowering when the source carried one.
    // `DtorDef` has the Block; `DtorDecl` is declaration-only.
    // For a `~T() = default;` (or a class without a user-written
    // dtor), the standard says the body acts like an empty
    // function — `append_member_destruction_to_dtors` then
    // appends the per-field / per-base dtor calls below. To make
    // the runtime able to *call* such a dtor (the interpreter
    // throws "function has no body" otherwise), seed an empty
    // Block here. Body lowering for `DtorDef` overwrites this
    // with the real body. Same shape the synthetic-class-dtor
    // path needs — without it, code like
    //   `~allocator() = default;`
    // got the IR Function but no body, and any call site (e.g.
    // a containing class's dtor that destroys an `allocator<T>`
    // field) hit a runtime error.
    if (dtor_ast.kind == NodeKind::DtorDef) {
        pending_bodies_.push_back({fn.get(), &dtor_ast, owning});
    } else {
        fn->body = make_node(IrKind::Block, dtor_ast);
    }
    owning->methods.push_back(fn.get());
    module_->functions.push_back(std::move(fn));
}

Class* Lowerer::class_for_qualifier(const Node& class_n) {
    // Accept a single bare `NameRef` (`Cls::m`) or the simple
    // two-component `Ns::Cls::m`; deeper paths fall through.
    const Declaration* class_decl = class_n.resolved_decl;
    // A pre-pinned decl that is not a TYPE can't be the qualifier —
    // the resolver may have bound the class-name component to the
    // CTOR (registered under the class's own name, #561). Discard it
    // and let the type-filtered lookup below re-derive the class.
    if (class_decl && class_decl->kind != DeclKind::Type) {
        class_decl = nullptr;
    }
    if (!class_decl && class_n.kind == NodeKind::NameRef
        && current_scope_) {
        LookupRequest req;
        req.path = {class_n.text};
        req.from_scope = current_scope_;
        req.tu = class_n.tu_index;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st_, req);
        if (res.found_any() && !res.is_ambiguous) {
            // A qualifier names a TYPE ([basic.lookup.qual]/1) — a
            // ctor Declaration shares the class's name and used to
            // break the unique-candidate requirement here (#561), so
            // filter to Type-kind candidates and take the unique one.
            const Declaration* type_pick = nullptr;
            bool multiple_types = false;
            for (const Declaration* d : res.candidates) {
                if (!d || d->kind != DeclKind::Type) continue;
                if (type_pick && type_pick != d) {
                    multiple_types = true;
                    break;
                }
                type_pick = d;
            }
            if (type_pick && !multiple_types) class_decl = type_pick;
        }
    }
    if (class_decl && class_decl->kind == DeclKind::Type
        && class_decl->ast_node) {
        auto it = class_ast_to_ir_.find(NodeKey{class_decl->ast_node});
        if (it != class_ast_to_ir_.end()) return it->second;
    }
    // #581 — the qualifier names a class-template SPECIALIZATION
    // (`d.A<int>::x`, `d.ns::A<int>::x`). Neither route above can
    // reach it: a `TemplateId` node has no `text` for the NameRef
    // lookup, and a `resolved_decl` pinned there names the PRIMARY
    // template, whose ClassDecl is not a key in `class_ast_to_ir_`
    // (only instantiations are). `lower_type` chases the template-id
    // through the instance registry to the instantiated class, the
    // same route `resolve_class_decl`'s CB-211 base-spec branch
    // takes. Without it the qualified member access lowered to a
    // "qualified member is not a data field" Placeholder.
    // So does an alias (`d.Base::f()` with `using Base = B;`) and a path that no
    // pass has resolved (`d.ns::B::f()`).
    if (class_n.kind == NodeKind::TemplateId
        || (class_n.kind == NodeKind::QualifiedName
            && !class_n.children.empty()
            && class_n.children.back()
            && (!class_decl || class_n.children.back()->kind == NodeKind::TemplateId))
        || (class_decl && class_decl->ast_node && class_decl->ast_node->kind != NodeKind::ClassDecl)) {
        TypePtr t = lower_type(class_n);
        if (t && t->kind == TypeKind::Struct) return t->class_def;
    }
    return nullptr;
}

Class* Lowerer::member_qualifier_class(Class* recv_cls,
                                       const Node& qualifier) {
    if (recv_cls && qualifier.kind == NodeKind::NameRef
        && !qualifier.is_global_qualified && !qualifier.text.empty()
        && recv_cls->leaf == qualifier.text) {
        return recv_cls;
    }
    if (Class* c = class_for_qualifier(qualifier)) return c;
    // The injected-class-name of a base that is an instance: `d.Q::v` over
    // `struct D : Q<int>` ([class.pre]/2).
    if (!recv_cls || qualifier.kind != NodeKind::NameRef || qualifier.is_global_qualified)
        return nullptr;
    Class* found = nullptr;
    std::vector<Class*> bases = recv_cls->bases;
    for (std::size_t i = 0; i < bases.size(); ++i) {
        Class* const b = bases[i];
        if (!b) continue;
        if (b->leaf.substr(0, b->leaf.find('<')) == qualifier.text) {
            if (found && found != b) return nullptr;
            found = b;
        }
        bases.insert(bases.end(), b->bases.begin(), b->bases.end());
    }
    if (found) return found;
    // `e.Base::m` for the member `using Base = B;` of the class of `e`.
    Scope* const own = recv_cls->ast_back ? st_.scope_for(recv_cls->ast_back) : nullptr;
    if (!own) return nullptr;
    Scope* const outer = std::exchange(current_scope_, own);
    Class* const named = class_for_qualifier(qualifier);
    current_scope_ = outer;
    return named;
}

Class* Lowerer::out_of_line_owner_class(const Node& def,
                                        const Node& class_n,
                                        const Node* qn) {
    // (1) The scope link. `owning_decl` is set on class scopes only, so
    // a link into a namespace (or none at all) falls through. A link
    // that names a class IS the answer even when that class has no IR
    // counterpart: re-deriving the class by name would only find a
    // DIFFERENT one.
    if (Scope* fn_scope = st_.scope_for(&def)) {
        Scope* owner = fn_scope->parent;
        if (owner && owner->owning_decl && owner->owning_decl->ast_node) {
            auto it = class_ast_to_ir_.find(
                NodeKey{owner->owning_decl->ast_node});
            return it != class_ast_to_ir_.end() ? it->second : nullptr;
        }
    }
    // (2) No link — scope_builder could not resolve the qualifier as a
    // path of plain names (a `TemplateId` component, #581) or it was
    // not built for this node. A path of plain names is looked up
    // WHOLE, from the namespace the definition is written in (never
    // by its bare last component, which may name an unrelated class).
    if (qn && qn->kind == NodeKind::QualifiedName
        && qn->children.size() >= 3) {
        LookupRequest req;
        for (std::size_t i = 0; i + 1 < qn->children.size(); ++i) {
            const Node* c = qn->children[i].get();
            if (!c || c->kind != NodeKind::NameRef) {
                req.path.clear();
                break;
            }
            req.path.push_back(c->text);
        }
        if (!req.path.empty()) {
            req.from_scope = collect_ns_scope_ ? collect_ns_scope_
                                               : &st_.root();
            req.tu = qn->tu_index;
            req.kind = LookupKind::Ordinary;
            apply_global_qualifier(st_, *qn, req);
            LookupResult res = lookup(st_, req);
            if (!res.found_any() || res.is_ambiguous) return nullptr;
            for (const Declaration* d : res.candidates) {
                if (!d || d->kind != DeclKind::Type || !d->ast_node) {
                    continue;
                }
                auto it = class_ast_to_ir_.find(NodeKey{d->ast_node});
                if (it != class_ast_to_ir_.end()) return it->second;
            }
            return nullptr;
        }
    }
    // (3) A one-component qualifier or a template-id one: the
    // qualifier's own resolver pin (and the #581 template-id route).
    return class_for_qualifier(class_n);
}

// The one member of `cands` (all owned by `cls`, same name, body-less)
// whose LOWERED parameter types equal the definition's `def_params`,
// or null when none or several do (the cv that lowering drops decides
// between several). `TypePtr` is canonical, so pointer
// equality is type equality — which is what makes `f(I)` with a
// class-scope `using I = int;` match `S::f(int)` / `S::f(S::I)`, a pair
// an AST-spelling comparison cannot see as the same signature. Lowered
// at the owning class scope: a parameter spelled through a class-scope
// alias resolves nowhere from namespace scope. A member's `params`
// carry the implicit `this` first unless it is static
// (`Function::is_static`), so the definition's list is compared
// against the params after it.
Function* Lowerer::pick_out_of_line_by_param_types(
        Class* cls, const std::vector<Function*>& cands,
        const std::vector<const Node*>& def_params) {
    Scope* saved = current_scope_;
    if (cls && cls->ast_back) {
        if (Scope* cs = st_.scope_for(cls->ast_back)) current_scope_ = cs;
    }
    std::vector<TypePtr> want;
    for (const Node* pd : def_params) {
        if (pd->children.empty() || !pd->children[0]) break;
        want.push_back(lower_param_type(*pd->children[0]));
    }
    current_scope_ = saved;
    if (want.size() != def_params.size()) return nullptr;
    std::vector<Function*> matches;
    for (Function* m : cands) {
        // The implicit object parameter exists iff the member is
        // non-static — a property of the CANDIDATE, never read off a
        // size difference (`int f(I); static int f(S*, I);` + `S::f(int)`
        // would otherwise match both).
        const std::size_t off = m->is_static ? 0 : 1;
        if (m->params.size() != want.size() + off) continue;
        bool same = true;
        for (std::size_t k = 0; k < want.size(); ++k) {
            if (!want[k] || m->params[k + off]->type != want[k]) {
                same = false;
                break;
            }
        }
        if (same) matches.push_back(m);
    }
    if (matches.size() < 2) return matches.empty() ? nullptr : matches[0];
    // The lowered types have no cv: `G(int&)` and `G(const int&)` are told
    // apart by what the declarations write. A parameter's own top-level cv
    // is no part of the signature ([dcl.fct]/5).
    const auto levels = [](const Node& pd, TypePtr type) {
        std::vector<unsigned> cv = callable_select::declared_cv_levels(
            pd.children.empty() ? nullptr : pd.children[0].get());
        if (type->kind != TypeKind::Reference) cv[0] = 0;
        return cv;
    };
    Function* target = nullptr;
    for (Function* m : matches) {
        const std::size_t off = m->is_static ? 0 : 1;
        bool same = true;
        for (std::size_t k = 0; k < want.size() && same; ++k) {
            const Node* pd = m->params[k + off]->ast_back;
            same = pd && levels(*pd, want[k]) == levels(*def_params[k], want[k]);
        }
        if (!same) continue;
        if (target) return nullptr;  // still ambiguous
        target = m;
    }
    return target;
}

namespace {

// Are `a` and `b` two different types? False is "one type, or not known": two
// classes of one name may be one class (#1024), and an array of unknown bound
// has no size to be compared.
bool types_provably_differ(TypePtr a, TypePtr b, int depth) {
    if (!a || !b || a == b || depth > 16) return false;
    if (a->kind != b->kind) return true;
    if (a->enum_of != b->enum_of || (a->member_of == nullptr) != (b->member_of == nullptr)) return true;
    switch (a->kind) {
        case TypeKind::Int:
            if (a->member_of) return types_provably_differ(a->member_type, b->member_type, depth + 1);
            return a->int_.kind != b->int_.kind;
        case TypeKind::Float: return a->float_.kind != b->float_.kind;
        case TypeKind::Reference:
            if (a->ref_is_rvalue != b->ref_is_rvalue) return true;
            [[fallthrough]];
        case TypeKind::Pointer: return types_provably_differ(a->pointee, b->pointee, depth + 1);
        case TypeKind::Array:
            return (a->array.size && b->array.size && a->array.size != b->array.size)
                || types_provably_differ(a->array.elem, b->array.elem, depth + 1);
        case TypeKind::Struct:
            return a->class_def && b->class_def && a->class_def->name != b->class_def->name;
        case TypeKind::Function: {
            if (a->param_types.size() != b->param_types.size()) return true;
            for (std::size_t i = 0; i < a->param_types.size(); ++i)
                if (types_provably_differ(a->param_types[i], b->param_types[i], depth + 1)) return true;
            return types_provably_differ(a->return_type, b->return_type, depth + 1);
        }
        default: return false;
    }
}

// The cv at each level of the type of a parameter, without its own
// ([dcl.fct]/5), that of an array with its elements ([dcl.array]/6); empty
// where a name on the way is not known to be a class or an enumeration, so
// that it may hide one.
std::vector<unsigned> parameter_cv_levels(const Node& type) {
    std::vector<unsigned> out;
    unsigned cur = 0;
    bool reference = false;
    const Node* t = &type;
    for (int hop = 0; t && hop < 32; ++hop) {
        const Node* const inner = t->children.empty() ? nullptr : t->children[0].get();
        if (t->kind == NodeKind::QualifiedType) {
            if (t->keyword_id == KeywordId::Const) cur |= 1u;
            if (t->keyword_id == KeywordId::Volatile) cur |= 2u;
            t = inner;
        } else if (t->kind == NodeKind::ReferenceType) {
            if (!out.empty()) return {};
            reference = true;
            cur = 0;
            t = inner;
        } else if (t->kind == NodeKind::PointerType) {
            out.push_back(cur);
            cur = 0;
            t = inner;
        } else if (t->kind == NodeKind::ArrayType) {
            // `int a[3]` is `int* a`.
            if (out.empty() && !reference) out.push_back(0);
            t = inner;
        } else if (const Node* const next = value_category::alias_hop_through_pin(t)) {
            t = next;
        } else {
            break;
        }
    }
    if (!t) return {};
    if (t->kind != NodeKind::BuiltinType || t->keyword_id == KeywordId::Auto
        || t->keyword_id == KeywordId::Decltype) {
        const Node* const leaf = t->kind == NodeKind::QualifiedName && !t->resolved_decl
            && !t->children.empty() && t->children.back() ? t->children.back().get() : t;
        const Declaration* const d = leaf->kind == NodeKind::NameRef || leaf->kind == NodeKind::QualifiedName
            ? leaf->resolved_decl : nullptr;
        if (!d || !d->ast_node || (d->ast_node->kind != NodeKind::ClassDecl
                                   && d->ast_node->kind != NodeKind::EnumDecl)) return {};
    }
    out.push_back(cur);
    if (!reference) out[0] = 0;
    return out;
}

struct ParameterTypes {
    std::vector<const Node*> types;
    bool ellipsis = false;
    bool pack = false;
};

ParameterTypes parameter_types_of(const Node* list) {
    ParameterTypes out;
    for (std::size_t i = 0; list && i < list->children.size(); ++i) {
        const Node* const p = list->children[i].get();
        if (!p) continue;
        if (p->kind == NodeKind::VariadicEllipsis) out.ellipsis = true;
        if (p->kind != NodeKind::ParamDecl) continue;
        if (p->is_pack) out.pack = true;
        out.types.push_back(p->children.empty() ? nullptr : p->children[0].get());
    }
    // `f(void)`
    if (out.types.size() == 1 && out.types[0] && out.types[0]->kind == NodeKind::BuiltinType
        && out.types[0]->keyword_id == KeywordId::Void) out.types.clear();
    return out;
}

const Node* parameter_list_of(const Node& fn) {
    for (const NodePtr& c : fn.children) if (c && c->kind == NodeKind::ParamList) return c.get();
    return nullptr;
}

}  // namespace

Lowerer::SameMember Lowerer::out_of_line_signature(const Class* cls, const Function& m, const Node& def) {
    const Node* const declared = m.ast_back;
    if (!cls || !cls->ast_back || !declared) return SameMember::Unknown;
    const bool function = declared->kind == NodeKind::FuncDecl || declared->kind == NodeKind::FuncDef;
    if (!function && declared->kind != NodeKind::CtorDecl && declared->kind != NodeKind::CtorDef) return SameMember::Unknown;
    const Node* const in_class = parameter_list_of(*declared);
    const Node* const written = parameter_list_of(def);
    if (!in_class || !written) return SameMember::Unknown;
    const ParameterTypes a = parameter_types_of(in_class), b = parameter_types_of(written);
    if (a.pack || b.pack) return SameMember::Unknown;
    if (a.types.size() != b.types.size() || a.ellipsis != b.ellipsis) return SameMember::No;
    if (function && ((declared->keyword_id == KeywordId::Const) != (def.keyword_id == KeywordId::Const)
                     || declared->is_volatile_method != def.is_volatile_method
                     || declared->punct_id != def.punct_id)) return SameMember::No;
    // A parameter is looked up in the class ([basic.lookup.unqual]/8).
    Scope* const saved = current_scope_;
    if (Scope* const own = st_.scope_for(cls->ast_back)) current_scope_ = own;
    bool differs = false, known = true;
    for (std::size_t i = 0; i < a.types.size() && !differs; ++i) {
        if (!a.types[i] || !b.types[i]) { known = false; continue; }
        const TypePtr x = lower_param_type(*a.types[i]), y = lower_param_type(*b.types[i]);
        differs = types_provably_differ(x, y);
        if (!x || x != y) known = false;
        if (differs || !x || x != y) continue;
        const std::vector<unsigned> p = parameter_cv_levels(*a.types[i]), q = parameter_cv_levels(*b.types[i]);
        differs = !p.empty() && p.size() == q.size() && p != q;
        known = known && !p.empty() && p == q;
    }
    current_scope_ = saved;
    return differs ? SameMember::No : known ? SameMember::Yes : SameMember::Unknown;
}

bool Lowerer::report_second_definition(const Class* cls, const Function& m, const Node& def) {
    const Node* const first = m.out_of_line_definition ? m.out_of_line_definition
        : m.ast_back && (m.ast_back->kind == NodeKind::FuncDef || m.ast_back->kind == NodeKind::CtorDef) ? m.ast_back
        : nullptr;
    // One definition in a header is in each file that reads it.
    if (!first || first == &def || first->tu_index != def.tu_index
        || (first->start_loc.line == def.start_loc.line && first->start_loc.column == def.start_loc.column)
        || out_of_line_signature(cls, m, def) != SameMember::Yes) return false;
    report_lowering_error(diag_loc(def), "redefinition of '" + std::string(cls->name) + "::"
                              + std::string(m.is_constructor ? cls->name : m.name) + "'");
    return true;
}

bool Lowerer::out_of_line_matches_no_declaration(const Class* cls, const Node& def, const Node& name) {
    if (!cls || !cls->ast_back || name.kind != NodeKind::QualifiedName || name.children.empty()
        || !name.children.back()) return false;
    const Node& leaf = *name.children.back();
    const Scope* const own = st_.scope_for(cls->ast_back);
    if (!own || own->kind != ScopeKind::Class) return false;
    if (leaf.kind == NodeKind::OperatorName) {
        // The operators that the class declares, but for one that is a template.
        std::size_t seen = 0;
        for (const Function* m : cls->methods) {
            const Node* const declared = m && m->owning_class == cls ? declarator_name_of(*m) : nullptr;
            if (!declared || !same_operator_name(*declared, leaf)) continue;
            if (out_of_line_signature(cls, *m, def) != SameMember::No) return false;
            ++seen;
        }
        return seen != 0;
    }
    if (leaf.kind != NodeKind::NameRef) return false;
    const auto found = own->by_name.find(leaf.text);
    if (found == own->by_name.end() || found->second.empty()) return false;
    for (const Declaration* d : found->second) {
        const auto it = d && d->kind == DeclKind::Function && !d->is_template && d->ast_node
            ? fn_ast_to_ir_.find(NodeKey{d->ast_node}) : fn_ast_to_ir_.end();
        if (it == fn_ast_to_ir_.end() || !it->second || it->second->owning_class != cls
            || out_of_line_signature(cls, *it->second, def) != SameMember::No) return false;
    }
    return true;
}

// #1922 — the loud exit of the out-of-line member route (the ctor /
// dtor routes keep theirs silent for now — see the note at the ctor
// tie). It fires ONLY where the program is provably ill-formed
// ([class.mfct]/2, [dcl.meaning]/1): either the owner class IS found
// and declares nothing of that name at all, or the qualifier is a path
// of plain names that names nothing from the scope the definition is
// written in. Every other unbound definition — a class cpplet has no
// IR counterpart for (a class nested in an explicit specialisation), a
// member declared through a function typedef (`FT f;`, no Function),
// an operator, a signature the matching cannot decide — is cpplet's
// own gap, and stays the silent skip it always was: an uncalled such
// member must not turn a valid program into an error.
bool Lowerer::out_of_line_unbound_is_ill_formed(const Node& name,
                                                const Class* cls) {
    if (name.kind != NodeKind::QualifiedName || name.children.size() < 2) {
        return false;
    }
    const Node* last = name.children.back().get();
    if (cls) {
        if (!last || last->kind != NodeKind::NameRef || !cls->ast_back) {
            return false;
        }
        const Scope* cs = st_.scope_for(cls->ast_back);
        if (!cs || cs->kind != ScopeKind::Class) return false;
        auto it = cs->by_name.find(last->text);
        return it == cs->by_name.end() || it->second.empty();
    }
    LookupRequest req;
    for (std::size_t i = 0; i + 1 < name.children.size(); ++i) {
        const Node* c = name.children[i].get();
        if (!c || c->kind != NodeKind::NameRef) return false;
        req.path.push_back(c->text);
    }
    req.from_scope = collect_ns_scope_ ? collect_ns_scope_ : &st_.root();
    req.tu = name.tu_index;
    req.kind = LookupKind::Ordinary;
    apply_global_qualifier(st_, name, req);
    return !lookup(st_, req).found_any();
}

void Lowerer::report_unbound_out_of_line(const Node& def,
                                         const Node& name,
                                         const Class* cls) {
    std::string spelled;
    if (name.kind == NodeKind::QualifiedName) {
        for (std::size_t i = 0; i < name.children.size(); ++i) {
            const Node* c = name.children[i].get();
            if (i) spelled += "::";
            spelled += (c && !c->text.empty()) ? std::string(c->text)
                : c && c->kind == NodeKind::OperatorName
                    ? "operator" + (c->punct_id == PunctuatorId::LeftParen ? std::string("()")
                                    : c->punct_id == PunctuatorId::LeftBracket ? std::string("[]")
                                                                               : std::string(punct_spelling(c->punct_id)))
                                               : std::string("<?>");
        }
    } else {
        spelled = name.text.empty() ? std::string("<?>")
                                    : std::string(name.text);
    }
    report_lowering_error(
        diag_loc(def),
        "out-of-line definition of '" + spelled
            + "' does not bind to a member declaration of "
            + (cls ? "'" + std::string(cls->name) + "'"
                   : std::string("any known class"))
            + "; its body would be dropped");
}

// Out-of-line destructor definition — `S::~S() { … }` at namespace
// scope. The parser gives this its own node kind
// (`OutOfLineDtorDef(Qualifier, NameRef, Block)`, see
// parser/rules/out_of_line_dtor.cpp), a shape that neither
// `collect_one_function` (which matches a `QualifiedName`
// declarator on a FuncDef) nor `collect_one_destructor` (which
// wants the in-class `DtorDef`) claimed — so `collect_functions`
// fell into its `default: return` and the body was dropped on the
// floor. The class kept the empty Block that its in-class
// `~S();` DECLARATION seeds, and the destructor ran as a no-op.
// Bind the Block to that already-built dtor Function the same way
// the out-of-line ordinary-method path binds a method body. #429.
void Lowerer::collect_out_of_line_destructor(const Node& n) {
    if (n.children.size() < 3) return;
    const Node* class_n = n.children[0].get();
    // The body is children[2] — a written `noexcept(cond)` FOLLOWS it
    // (#3205) — and a function-try-block is a body too.
    const Node* body = n.children[2].get();
    if (!class_n || !body
        || (body->kind != NodeKind::Block && body->kind != NodeKind::TryStmt)) return;
    // #931 — prefer the scope link, exactly as
    // `collect_out_of_line_constructor` does, and for the same
    // reason. `class_for_qualifier` needs either a Type-pinned
    // `resolved_decl` on the qualifier or a live `current_scope_` to
    // re-derive one; at namespace scope — where every out-of-line
    // definition sits — `current_scope_` is null, so only the pinned
    // decl is left. And the moment the class declares ANY
    // constructor, the qualifier's `P` resolves to that ctor rather
    // than to the class (ctors are registered under the class's own
    // name, #561), the pin is discarded as non-Type, and the lookup
    // that would have recovered it cannot run. The result was a
    // destructor body dropped on the floor with no diagnostic — for
    // every class that has a constructor, which is to say almost all
    // of them. scope_builder nested this definition's own scope
    // inside the OWNER's class scope, so that link names the class
    // unambiguously and needs no lookup at all.
    Class* cls = out_of_line_owner_class(n, *class_n, nullptr);
    if (!cls) return;  // #1922 audit: silent, see the ctor route
    // The in-class declaration produced exactly one dtor owned by
    // this class — dtors can't be overloaded, so no signature
    // matching is needed (unlike the ordinary out-of-line method
    // path, which bails when several same-named methods are
    // body-less).
    Function* dtor = nullptr;
    for (Function* m : cls->methods) {
        if (!m || !m->is_destructor) continue;
        if (m->owning_class != cls) continue;
        dtor = m;
        break;
    }
    if (!dtor) return;
    fn_ast_to_ir_.emplace(NodeKey{&n}, dtor);
    dtor->out_of_line_definition = &n;
    pending_bodies_.push_back({dtor, &n, cls});
}

// Out-of-line constructor definition — `S::S(...) { … }` at namespace
// scope. Sibling of `collect_out_of_line_destructor`: the parser gives
// it an ordinary `CtorDef`, but with a `QualifiedName` where the
// in-class form has a bare `NameRef`, so the ClassBody walk (the only
// caller of `collect_one_constructor`) never sees it and the body was
// dropped on the floor — the class kept the body-less ctor its
// in-class `S(...);` DECLARATION seeded, so the object was left
// scalar-initialized and every mem-initializer silently skipped.
// Bind the CtorDef to that already-built Function, the same way the
// out-of-line ordinary-method path binds a method body. #548.
void Lowerer::collect_out_of_line_constructor(const Node& n) {
    if (n.children.size() < 3) return;
    const Node* name_n = n.children[0].get();
    const Node* params_n = n.children[1].get();
    const Node* body = n.children.back().get();
    if (!name_n || name_n->kind != NodeKind::QualifiedName) return;
    if (name_n->children.size() < 2) return;
    if (!params_n || params_n->kind != NodeKind::ParamList) return;
    // `S::S() try : a(1) { … } catch (…) { … }` carries a TryStmt here.
    if (!body
        || (body->kind != NodeKind::Block && body->kind != NodeKind::TryStmt)) return;
    const Node* class_n = name_n->children[name_n->children.size() - 2].get();
    if (!class_n) return;
    // scope_builder nested this definition's Function scope directly
    // inside the OWNER's class scope, so that link names the class
    // exactly. Prefer it over `class_for_qualifier`, whose bare-name
    // lookup starts from the collect walk's scope — null at namespace
    // scope, which is where every out-of-line definition sits, so a
    // class declared inside a `namespace` was never found.
    Class* cls = out_of_line_owner_class(n, *class_n, name_n);
    if (!cls) return;  // #1922 audit: silent, see the tie below

    std::vector<const Node*> def_params;
    for (const auto& pd : params_n->children) {
        if (pd && pd->kind == NodeKind::ParamDecl) def_params.push_back(pd.get());
    }
    // Every constructor of a class carries the same name, so arity is
    // the first cut. `params` carries the implicit `this` at index 0.
    std::vector<Function*> by_arity;
    for (Function* m : cls->methods) {
        if (!m || !m->is_constructor) continue;
        if (m->owning_class != cls) continue;
        if (m->body) continue;
        if (m->params.size() != def_params.size() + 1) continue;
        by_arity.push_back(m);
    }
    Function* target = nullptr;
    if (by_arity.size() == 1) {
        target = by_arity.front();
        if (out_of_line_signature(cls, *target, n) == SameMember::No) target = nullptr;
    } else if (!by_arity.empty()) {
        // A same-arity overload set — compare lowered parameter types.
        target = pick_out_of_line_by_param_types(cls, by_arity, def_params);
    }
    // A tie leaves the body unbound rather than attaching it to the
    // wrong constructor.
    // #1922 audit: this exit is still SILENT. Made loud, it fires
    // on std/complex's three converting constructors defined out of
    // line on the explicit specialisations (`complex<float>::
    // complex(const complex<double>&)`, std/complex:151-153) — a
    // pre-existing unbound body (a use reads a Placeholder) that
    // would turn every `#include <complex>` into an error. Filed;
    // arm this together with that fix.
    if (!target) {
        // #1936 — but where every constructor of the class is another one.
        bool other = cls->ast_back != nullptr;
        for (std::size_t i = 0; other && i < cls->ast_back->children.size(); ++i) {
            const Node* const body = cls->ast_back->children[i].get();
            if (!body || body->kind != NodeKind::ClassBody) continue;
            for (const NodePtr& c : body->children)
                if (c && c->kind == NodeKind::TemplateDecl) other = false;
        }
        for (const Function* m : cls->methods)
            if (other && m && m->is_constructor && m->owning_class == cls && !m->implicitly_declared)
                other = out_of_line_signature(cls, *m, n) == SameMember::No;
        if (other) report_unbound_out_of_line(n, *name_n, cls);
        return;
    }
    if (report_second_definition(cls, *target, n)) return;
    fn_ast_to_ir_.emplace(NodeKey{&n}, target);
    // #1053 — `A::A() = default;`. The parser hands this over with the
    // same CtorDef shape as any other out-of-line ctor, only flagged
    // and carrying an EMPTY Block (there is no user body to spell).
    // Lowering that block would install exactly the empty body this
    // issue is about, so hand the ctor to the ONE memberwise synthesis
    // in `synthesize_implicit_constructors` instead — it runs after
    // this collect and fills the body iff `is_explicitly_defaulted`
    // and `!body`, which is precisely what the in-class `= default`
    // gets. No second copy of the memberwise walk.
    //
    // Deliberately WITHOUT `has_pending_definition`: that flag promises
    // a body is queued, and the synthesis legitimately produces NONE
    // for a class with nothing to construct (`struct A { A(); };`
    // + `A::A() = default;`). Claiming a runtime body there made
    // `ctor_has_runtime_body` emit a Call the interpreter then trapped
    // on as "function 'A' has no body". Leaving it unset is what makes
    // this form indistinguishable from the in-class `= default` at
    // every callability predicate, which is the whole point.
    if (n.is_defaulted) {
        target->defaulted_out_of_line = true;
        return;
    }
    // #928 — from here on this ctor IS defined; the body just isn't
    // lowered yet. Say so, or every callability predicate keeps
    // reading `target`'s in-class `CtorDecl` ast_back as
    // declared-only and routes the call site to a positional
    // field-write instead.
    target->has_pending_definition = true;
    target->out_of_line_definition = &n;
    pending_bodies_.push_back({target, &n, cls});
}

// B3 Tier 2c — for each `__cpplet_coro_*` compiler-builtin
// Declaration that scope-builder injected, synth a stub
// `ir::Function` and register it in `fn_ast_to_ir_`. The stub's
// body stays empty — a call of it is the operation
// `Function::intrinsic` names. Without this, lower_call
// can't resolve a callee for the AST's `__cpplet_coro_*(...)`
// expressions and emits a "call target unresolved" placeholder.
void Lowerer::register_cpplet_intrinsic_stubs() {
    for (auto& kv : st_.root().by_name) {
        for (const Declaration* d : kv.second) {
            if (!d || !d->is_compiler_builtin) continue;
            if (d->kind != DeclKind::Function) continue;
            // The two GCC / clang builtins that end the program
            // (`__builtin_unreachable`, `__builtin_trap`) take the same
            // route: a void stub.
            const bool trap_builtin = d->name == "__builtin_unreachable"
                                   || d->name == "__builtin_trap";
            if (!trap_builtin
                && (d->name.size() < 9
                    || d->name.substr(0, 9) != "__cpplet_")) continue;
            if (!d->ast_node) continue;
            if (fn_ast_to_ir_.count(NodeKey{d->ast_node})) continue;
            auto fn = std::make_unique<Function>();
            fn->name = d->name;
            fn->return_type = module_->types.void_t();
            if (d->name == "__cpplet_coro_done")
                fn->return_type = module_->types.bool_t();
            else if (d->name == "__cpplet_coro_promise" || d->name == "__cpplet_coro_from_promise"
                     || d->name == "__cpplet_va_area")
                fn->return_type = module_->types.pointer_to(module_->types.void_t());
            fn->ast_back = d->ast_node;
            fn->is_intrinsic_stub = true;
            fn_ast_to_ir_[NodeKey{d->ast_node}] = fn.get();
            module_->functions.push_back(std::move(fn));
        }
    }
}

// Walk the resolved AST for `VarDecl`s sitting at namespace scope
// (Root / NamespaceDecl bodies). Each one becomes a `GlobalVar`
// entry in `module_->globals`; the Declaration → GlobalVar*
// mapping in `global_var_map_` lets later expression lowering emit
// `IrKind::GlobalRef`. Initializer lowering is deferred to
// `lower_global_initializers` so functions referenced from the
// init have already been collected.
//
// `parent_scope` carries the scope each child VarDecl is
// registered in — Root nodes start with the global scope; the
// NamespaceDecl case descends into its `introduced_scope` so
// VarDecls inside `namespace ns { … }` look up correctly.
void Lowerer::collect_globals(const Node& n) {
    collect_globals_inner(n, &st_.root());
}

// H11 — a static data member of an EXPLICIT class specialisation is
// not a templated entity: its head-less definition (`int X<long>::n =
// next();`) is an ordinary namespace-scope definition whose dynamic
// initialisation is ordered by its position in the file
// ([basic.start.dynamic]/2), exactly as `int S::n = next();` of a plain
// class. The plain-class route finds its Declaration by a NameRef path
// lookup; a TemplateId qualifier has no such path, so lower it as a
// type (classes are collected by now) and read the member in the class
// it names — when that class IS a user-written specialisation. (The
// merge pass leaves this form alone for the same reason:
// merge_out_of_line_template_members.cpp `try_merge_static_member_def`.)
Declaration* Lowerer::explicit_spec_static_member_of(const Node& qn,
                                                     Scope* parent_scope) {
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() != 2) {
        return nullptr;
    }
    const Node* qual = qn.children[0].get();
    const Node* leaf = qn.children[1].get();
    if (!qual || qual->kind != NodeKind::TemplateId || !leaf
        || leaf->kind != NodeKind::NameRef) {
        return nullptr;
    }
    Scope* saved_scope = current_scope_;
    current_scope_ = parent_scope;
    TypePtr t = lower_type(*qual);
    current_scope_ = saved_scope;
    if (!t || t->kind != TypeKind::Struct || !t->class_def
        || !t->class_def->ast_back) {
        return nullptr;
    }
    Scope* cls_scope = st_.scope_for(t->class_def->ast_back);
    if (!cls_scope || !cls_scope->owning_decl
        || !cls_scope->owning_decl->specialization_of) {
        return nullptr;
    }
    const auto* hit = cls_scope->find_direct(leaf->text);
    if (!hit) return nullptr;
    Declaration* found = nullptr;
    for (Declaration* cand : *hit) {
        if (!cand || cand->kind != DeclKind::Variable) continue;
        if (!cand->is_static_member) return nullptr;
        if (found) return nullptr;
        found = cand;
    }
    return found;
}

bool belongs_to_std(const Declaration& d) {
    const Scope* outermost = nullptr;
    for (const Scope* s = d.owning_scope; s && s->parent; s = s->parent)
        if (s->kind == ScopeKind::Namespace) outermost = s;
    const Node* ns = outermost ? outermost->ast_node : nullptr;
    return ns && ns->kind == NodeKind::NamespaceDecl && !ns->children.empty()
           && ns->children[0]->kind == NodeKind::NameRef && ns->children[0]->text == "std";
}

void Lowerer::collect_globals_inner(const Node& n, Scope* parent_scope,
                                     bool is_thread_local, bool is_inline) {
    switch (n.kind) {
        case NodeKind::Root:
        case NodeKind::NamespaceBody:
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                const auto& c = n.children[i];
                if (!c) continue;
                if (c->is_explicit_class_instantiation
                    && !c->children.empty() && c->children[0]) {
                    Scope* saved = current_scope_;
                    current_scope_ = parent_scope;
                    TypePtr type = lower_type(*c->children[0]);
                    current_scope_ = saved;
                    if (type && type->class_def && type->class_def->ast_back)
                        explicitly_instantiated_classes_.insert(type->class_def->ast_back);
                }
                collect_globals_inner(*c, parent_scope, is_thread_local,
                                      is_inline);
            }
            return;
        case NodeKind::NamespaceDecl: {
            // Descend into the body using the namespace's introduced
            // scope. scope_for(NamespaceDecl) returns the namespace
            // Scope; without it the inner VarDecls would look up in
            // the parent (root) scope.
            Scope* inner_scope = parent_scope;
            if (Scope* s = st_.scope_for(&n)) inner_scope = s;
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::NamespaceBody) {
                    collect_globals_inner(*c, inner_scope, is_thread_local,
                                          is_inline);
                }
            }
            return;
        }
        case NodeKind::TemplateDecl:
            // An explicit static-member specialization is an ordinary
            // definition, even when its enclosing class is instantiated.
            if (n.children.size() >= 2 && n.children[0] && n.children[1]
                && n.children[0]->kind == NodeKind::TemplateParamList
                && n.children[0]->children.empty()
                && (n.children[1]->kind == NodeKind::VarDecl
                    || n.children[1]->kind == NodeKind::DeclModifierList)) {
                collect_globals_inner(*n.children[1], parent_scope,
                                      is_thread_local, is_inline);
            }
            // So are the in-class definitions of an explicit specialisation
            // of a class (#3200). The module's class is the registry's tree,
            // not this node.
            if (n.children.size() >= 2 && n.children[0] && n.children[1]
                && n.children[0]->kind == NodeKind::TemplateParamList && n.children[0]->children.empty()
                && n.children[1]->kind == NodeKind::ClassDecl && !n.children[1]->children.empty()
                && n.children[1]->children[0] && n.children[1]->children[0]->kind == NodeKind::TemplateId) {
                Scope* saved_scope = current_scope_;
                current_scope_ = parent_scope;
                const TypePtr t = lower_type(*n.children[1]->children[0]);
                current_scope_ = saved_scope;
                if (t && t->kind == TypeKind::Struct && t->class_def && t->class_def->ast_back)
                    note_in_class_static_positions(*t->class_def->ast_back);
            }
            return;
        case NodeKind::DeclModifierList: {
            // `inline T name = …;` / `constexpr T name = …;` — the
            // VarDecl sits as the last non-keyword child. Also scan
            // for `thread_local` so the inner VarDecl handler can
            // tag the resulting `GlobalVar::is_thread_local`.
            // `inline` likewise (the VarDecl arm asks it).
            bool tl = is_thread_local;
            bool inl = is_inline;
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::TokenKw
                    && c->keyword_id == KeywordId::ThreadLocal) {
                    tl = true;
                }
                if (c && c->kind == NodeKind::TokenKw
                    && c->keyword_id == KeywordId::Inline) {
                    inl = true;
                }
            }
            for (std::size_t k = n.children.size(); k > 0; --k) {
                const Node* c = n.children[k - 1].get();
                if (!c) continue;
                if (c->kind == NodeKind::TokenKw) continue;
                collect_globals_inner(*c, parent_scope, tl, inl);
                break;
            }
            return;
        }
        case NodeKind::ClassDecl:
            note_in_class_static_positions(n);
            return;
        case NodeKind::VarDecl: {
            if (n.children.size() < 2 || !n.children[1]) return;
            const Node& name_n = *n.children[1];
            // Find the Declaration registered against this VarDecl.
            // For an out-of-line static-member definition the
            // declarator is a QualifiedName (`X::less`) — the
            // Declaration lives in the class scope, not in
            // `parent_scope`. `register_var_decl` re-pointed the
            // in-class Decl's `ast_node` to this out-of-line
            // VarDecl, so the lookup-by-ast_node check still
            // matches; we just need to walk the qualified path
            // to reach the right scope.
            Declaration* d = nullptr;
            if (name_n.kind == NodeKind::NameRef && parent_scope) {
                if (auto it = parent_scope->by_name.find(name_n.text);
                    it != parent_scope->by_name.end()) {
                    for (Declaration* cand : it->second) {
                        if (cand && cand->ast_node == &n) {
                            d = cand;
                            break;
                        }
                    }
                }
            } else if (name_n.kind == NodeKind::QualifiedName
                       && parent_scope) {
                std::vector<std::string_view> path;
                bool ok = true;
                for (const auto& c : name_n.children) {
                    if (!c || c->kind != NodeKind::NameRef) {
                        ok = false; break;
                    }
                    path.push_back(c->text);
                }
                if (ok && path.size() >= 2) {
                    LookupRequest req;
                    req.path = std::move(path);
                    req.from_scope = parent_scope;
                    req.tu = n.tu_index;   // the class is one of this file
                    req.kind = LookupKind::Ordinary;
                    LookupResult res = lookup(st_, req);
                    if (res.found_any() && !res.is_ambiguous) {
                        for (const Declaration* cand : res.candidates) {
                            if (cand && cand->kind == DeclKind::Variable
                                && cand->ast_node == &n) {
                                d = const_cast<Declaration*>(cand);
                                break;
                            }
                        }
                    }
                } else if (!ok) {
                    d = explicit_spec_static_member_of(name_n,
                                                       parent_scope);
                    // `template <> int C<int>::n = m;`: the copy in the instance, in whose class
                    // the names of the initializer are looked up ([basic.lookup.unqual]/8).
                    if (d && d->ast_node && d->ast_node != &n && d->ast_node->is_out_of_line_static_def
                        && d->ast_node->children.size() == n.children.size()) {
                        collect_globals_inner(*d->ast_node, d->owning_scope, is_thread_local, is_inline);
                        return;
                    }
                    // The state the plain-class route reaches through
                    // scope_builder's `register_var_decl` re-point: the
                    // in-class Declaration names its DEFINITION, so a
                    // read folds / initialises from it (`const int
                    // X<long>::n = 5;` as an array bound).
                    // An initializer-less definition of a member whose
                    // in-class declaration holds the initializer adds
                    // storage only: the in-class node stays, and
                    // `collect_static_data_members` files the storage
                    // from it (same merge rule as the plain route).
                    if (d && !global_var_map_.count(d)) {
                        if (!ast_helpers::static_member_def_supersedes(
                                d->ast_node, n)) {
                            return;
                        }
                        d->ast_node = &n;
                    }
                }
            }
            if (!d) return;
            if (d->kind != DeclKind::Variable) return;
            if (global_var_map_.count(d)) return;
            // `extern T name;` declarations without an
            // initializer get skipped at V1 — no storage, no
            // way to bind. The two cases that matter for the
            // initial cout/cerr roll-out both carry an init.
            // `lower_type` consults `current_scope_` for class-
            // name lookups; pin the parent scope while we
            // resolve so a `ost` written inside `namespace std
            // { ost cout{0}; }` finds `std::ost` rather than
            // failing the root-scope lookup.
            Scope* saved_scope = current_scope_;
            current_scope_ = parent_scope;
            TypePtr type = nullptr;
            if (n.children[0]) type = lower_type(*n.children[0]);
            // `static const std::uint8_t kBlob[] = {…};` and
            // `extern const std::uint8_t kBlob[];` — a declarator
            // whose `ArrayType` carries no bound. `lower_type`
            // answers null for it, and the `!type` return below then
            // dropped the global ENTIRELY, so every `kBlob[i]` in the
            // TU lowered to `Placeholder "subscript: base has no
            // type"` and the `&kBlob[i]` above it reached the IR
            // untyped. The local route has recovered the bound from
            // the initialiser since #618/#1205; this is the same one
            // answer (`deduced_array_type`), plus the incomplete
            // (`extern`) case neither route had.
            if (!type && n.children[0]) {
                type = deduced_array_type(
                    *n.children[0],
                    (n.children.size() >= 3 && n.children[2])
                        ? n.children[2].get()
                        : nullptr);
            }
            const std::int64_t align_req = declared_alignment(n);
            current_scope_ = saved_scope;
            if (!type) return;
            auto gv = std::make_unique<GlobalVar>();
            gv->name = d->name;
            gv->type = type;
            gv->start_loc = n.start_loc;
            gv->ast_back = &n;
            gv->is_thread_local = is_thread_local;
            gv->align_req = align_req;
            gv->declared_only = d->is_extern_decl;
            // #691 — a `constexpr` global's initializer is manifestly
            // constant-evaluated ([expr.const]/20).
            gv->is_constexpr = d->is_constexpr;
            gv->is_constinit = d->is_constinit;
            gv->definition_on_use = d->is_implicit_instance;
            // A namespace-scope DEFINITION reached by this walk — a plain
            // global, an out-of-line static data member of a plain class
            // or of an explicit specialisation — is ordered by its
            // position; `stamp_ordered_dynamic_init` decides whether its
            // initialiser is dynamic at all. A templated one (never reached
            // here) is unordered and keeps the first-read route.
            // #3200 — an `inline` variable is partially ordered: within
            // one translation unit it is initialised in definition order
            // too ([basic.start.dynamic]/3.1), and an earlier initialiser
            // that reads it sees its zero (/6). Not so an object of the
            // library: `std::cout` is there for every initialiser of the
            // program ([iostream.objects.overview]/3).
            gv->init_ordered = !d->is_constexpr && !(is_inline && belongs_to_std(*d));
            if (d->owning_scope && d->owning_scope->kind == ScopeKind::Class) {
                static_member_access_scopes_[gv.get()] = d->owning_scope;
            }
            global_var_map_[d] = gv.get();
            module_->globals.push_back(std::move(gv));
            return;
        }
        default:
            return;
    }
}

// `template<class T> char h<T>::marker = 0;` at namespace scope: a
// TemplateDecl wrapping a VarDecl whose declarator is
// `QualifiedName(TemplateId(NameRef h, …), NameRef marker)`. Match on
// the primary-template name plus the member name — the template
// argument list is the primary's own parameter list (`h<T>`), so it
// carries no information about which instance we're serving.
const Node* Lowerer::find_out_of_line_member_def(
    const Node& root, std::string_view base_name,
    std::string_view member_name) {
    for (const auto& top : root.children) {
        if (!top) continue;
        const Node* n = top.get();
        while (n && n->kind == NodeKind::DeclModifierList) {
            n = wrapped_decl(*n);
        }
        if (!n || n->kind != NodeKind::TemplateDecl) continue;
        // `template <> int X<char>::n = 4;` defines the member of ONE
        // instance; `apply_member_specializations` hands it to that
        // instance, and it is no definition for any other.
        if (!n->children.empty() && n->children[0]
            && n->children[0]->kind == NodeKind::TemplateParamList
            && n->children[0]->children.empty()) {
            continue;
        }
        const Node* vd = nullptr;
        for (const auto& c : n->children) {
            if (!c) continue;
            const Node* inner = c.get();
            while (inner && inner->kind == NodeKind::DeclModifierList) {
                inner = wrapped_decl(*inner);
            }
            if (inner && inner->kind == NodeKind::VarDecl) {
                vd = inner;
                break;
            }
        }
        if (!vd || vd->children.size() < 3 || !vd->children[1]
            || !vd->children[2]) {
            continue;
        }
        const Node& qn = *vd->children[1];
        if (qn.kind != NodeKind::QualifiedName || qn.children.size() != 2) {
            continue;
        }
        const Node* qual = qn.children[0].get();
        const Node* leaf = qn.children[1].get();
        if (!qual || !leaf || leaf->kind != NodeKind::NameRef) continue;
        if (leaf->text != member_name) continue;
        if (qual->kind != NodeKind::TemplateId || qual->children.empty()) {
            continue;
        }
        const Node* qual_name = qual->children[0].get();
        if (!qual_name || qual_name->kind != NodeKind::NameRef) continue;
        if (qual_name->text != base_name) continue;
        return vd;
    }
    return nullptr;
}

bool Lowerer::static_definition_on_use(const Scope* scope) {
    for (const Scope* owner = scope; owner
         && owner->kind != ScopeKind::Namespace
         && owner->kind != ScopeKind::Global; owner = owner->parent) {
        if (!owner->ast_node) continue;
        if (explicitly_instantiated_classes_.count(owner->ast_node)) return false;
        const Declaration* instance = instance_decl_of(*owner->ast_node);
        if (!instance) continue;
        if (!instance->specialization_of || !instance->specialization_args)
            return false;
        const auto is_explicit = [](const Declaration* spec) {
            const Node* const head = spec ? spec->template_decl_node : nullptr;
            return head && !head->children.empty() && head->children[0]
                && head->children[0]->kind == NodeKind::TemplateParamList && head->children[0]->children.empty();
        };
        // Which one is chosen matters only where an explicit specialization can be.
        const auto& specs = st_.specializations_of(instance->specialization_of);
        if (std::none_of(specs.begin(), specs.end(), is_explicit)
            && st_.qualified_specializations_named(instance->specialization_of->name).empty()) return true;
        std::vector<const Node*> args;
        for (const auto& arg : instance->specialization_args->children)
            args.push_back(arg.get());
        SpecMatch match = select_specialization(st_, *instance->specialization_of,
                                               args);
        if (match.ambiguous || match.undecided) return false;
        return !is_explicit(match.spec);
    }
    return false;
}

void Lowerer::note_in_class_static_positions(const Node& class_decl) {
    for (const auto& body : class_decl.children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& mem : body->children) {
            if (!mem) continue;
            if (mem->kind == NodeKind::ClassDecl) {
                note_in_class_static_positions(*mem);
                continue;
            }
            bool has_static = false;
            const Node* vd = mem.get();
            while (vd && vd->kind == NodeKind::DeclModifierList) {
                for (const auto& kw : vd->children) {
                    if (kw && kw->kind == NodeKind::TokenKw
                        && kw->keyword_id == KeywordId::Static) {
                        has_static = true;
                    }
                }
                vd = wrapped_decl(*vd);
            }
            if (!has_static || !vd || vd->kind != NodeKind::VarDecl) continue;
            in_class_static_pos_.emplace(
                vd, std::make_pair(module_->globals.size(),
                                   in_class_static_pos_.size()));
        }
    }
}

void Lowerer::collect_static_data_members(const Node& root, std::size_t from) {
    // #3191 — the in-class definitions `note_in_class_static_positions`
    // placed: (globals index, walk sequence, storage), merged into
    // `module_->globals` at their source positions after the walk.
    struct Placed {
        std::size_t pos;
        std::size_t seq;
        std::unique_ptr<GlobalVar> gv;
    };
    std::vector<Placed> placed;
    // Iterating `module_->classes` covers source-level classes and
    // template instances alike — `collect_classes` already walked the
    // InstanceRegistry trees. New globals are appended to
    // `module_->globals`, which this loop doesn't read, so growing that
    // vector mid-walk is safe.
    for (std::size_t ci = from; ci < module_->classes.size(); ++ci) {
        const auto& cls = module_->classes[ci];
        if (!cls || !cls->ast_back) continue;
        Scope* cls_scope = st_.scope_for(cls->ast_back);
        if (!cls_scope) continue;
        // Registry identity distinguishes implicit instances (including
        // partial-specialization instances and nested classes) from source
        // explicit specializations. Never infer ownership from the name.
        const bool definition_on_use = static_definition_on_use(cls_scope);
        // `h<int>` → `h`. A non-instance class keeps its own name, and
        // `find_out_of_line_member_def` then simply finds nothing.
        // #1037 — the out-of-line definition spells the class the way
        // the source wrote it (`int S::x = 5;`), so match the SPELLED
        // name, not the qualified identity.
        std::string_view base_name = cls->leaf;
        if (auto lt = base_name.find('<'); lt != std::string_view::npos) {
            base_name = base_name.substr(0, lt);
        }
        for (const auto& body : cls->ast_back->children) {
            if (!body || body->kind != NodeKind::ClassBody) continue;
            for (const auto& mem : body->children) {
                if (!mem) continue;
                // `static` may sit on any level of a nested
                // DeclModifierList chain (`static inline T m = …;`).
                bool has_static = false;
                bool has_inline = false;
                bool has_thread_local = false;
                std::vector<const Node*> modifier_lists;
                const Node* vd = mem.get();
                while (vd && vd->kind == NodeKind::DeclModifierList) {
                    modifier_lists.push_back(vd);
                    for (const auto& kw : vd->children) {
                        if (kw && kw->kind == NodeKind::TokenKw
                            && kw->keyword_id == KeywordId::Static) {
                            has_static = true;
                        }
                        if (kw && kw->kind == NodeKind::TokenKw
                            && kw->keyword_id == KeywordId::Inline) {
                            has_inline = true;
                        }
                        if (kw && kw->kind == NodeKind::TokenKw
                            && kw->keyword_id == KeywordId::ThreadLocal) {
                            has_thread_local = true;
                        }
                    }
                    vd = wrapped_decl(*vd);
                }
                if (!has_static || !vd || vd->kind != NodeKind::VarDecl) {
                    continue;
                }
                if (vd->children.size() < 2 || !vd->children[0]
                    || !vd->children[1]
                    || vd->children[1]->kind != NodeKind::NameRef) {
                    continue;
                }
                std::string_view member_name = vd->children[1]->text;
                Declaration* d = nullptr;
                if (const auto* hit = cls_scope->find_direct(member_name)) {
                    for (Declaration* cand : *hit) {
                        if (cand && cand->kind == DeclKind::Variable) {
                            d = cand;
                            break;
                        }
                    }
                }
                if (!d) continue;
                if (global_var_map_.count(d)) continue;
                // Where does the initializer live? Either on the
                // declaration itself (`static inline T m = e;`, or an
                // out-of-line definition scope_builder already
                // re-pointed `ast_node` at), or on a namespace-scope
                // `template<class T> T C<T>::m = e;`.
                // An out-of-line definition the merge pass spliced into
                // the class (`is_out_of_line_static_def`) IS the
                // definition even without an initialiser (`template
                // <class T> int X<T>::z;` — zero-initialised static
                // storage, [basic.start.static]/2).
                // #3190 — an `inline` member's in-class declaration is
                // its definition with or without an initializer
                // ([class.static.data]/4): `static inline L t;` is
                // default-initialised, and there is no other definition.
                const Node* def = d->ast_node;
                if (!def || def->kind != NodeKind::VarDecl
                    || ((def->children.size() < 3 || !def->children[2])
                        && !def->is_out_of_line_static_def
                        && !(has_inline && def == vd))) {
                    def = find_out_of_line_member_def(root, base_name,
                                                       member_name);
                }
                if (!def) continue;
                // The type comes from the IN-CLASS declaration, which
                // for an instance is already substituted (`T` → `int`);
                // the out-of-line template's spelling still mentions the
                // primary's parameters.
                Scope* saved_scope = current_scope_;
                current_scope_ = cls_scope;
                TypePtr type = lower_type(*vd->children[0]);
                std::int64_t align_req = 0;
                for (const Node* list : modifier_lists) {
                    align_req = std::max(align_req, declared_alignment(*list));
                }
                current_scope_ = saved_scope;
                if (!type) continue;
                // #2201: scalar constexpr objects are collected on use by
                // constexpr_member_object. Class/array members still need
                // eager storage and the ordinary aggregate initialization.
                if (d->is_constexpr && type->kind != TypeKind::Struct
                    && type->kind != TypeKind::Array) {
                    continue;
                }
                auto gv = std::make_unique<GlobalVar>();
                gv->name = st_.intern(std::string(cls->name) + "::"
                                       + std::string(member_name));
                gv->type = type;
                gv->start_loc = vd->start_loc;
                gv->ast_back = def;
                gv->definition_on_use = definition_on_use;
                gv->maybe_constexpr = d->is_constexpr
                    || (definition_on_use && (def != vd || def->is_out_of_line_static_def));
                // #3231 — `static inline thread_local int n = 6;`: the
                // storage duration of the in-class declaration is the
                // variable's ([dcl.stc]/1 puts `thread_local` on every
                // declaration of it), one object per thread
                // ([basic.stc.thread]/1), as for a namespace-scope one.
                gv->is_thread_local = has_thread_local;
                gv->align_req = align_req;
                global_var_map_[d] = gv.get();
                static_member_access_scopes_[gv.get()] = cls_scope;
                // #3191 — an in-class DEFINITION of a class the namespace
                // walk passed is initialised at its own position, not
                // after every namespace-scope definition (`struct SM {
                // static L s; static inline L t{}; }; L SM::s;` builds
                // `t` first). An instance's member (unordered, never
                // walked) and an out-of-line definition keep their place.
                if (def == vd) {
                    if (auto it = in_class_static_pos_.find(vd);
                        it != in_class_static_pos_.end()) {
                        // (ordered as a namespace-scope `inline` variable)
                        gv->init_ordered = !d->is_constexpr && !belongs_to_std(*d);
                        placed.push_back(Placed{it->second.first,
                                                it->second.second,
                                                std::move(gv)});
                        continue;
                    }
                }
                module_->globals.push_back(std::move(gv));
            }
        }
    }
    if (placed.empty()) return;
    std::stable_sort(placed.begin(), placed.end(),
                     [](const Placed& a, const Placed& b) {
                         return a.pos != b.pos ? a.pos < b.pos : a.seq < b.seq;
                     });
    std::vector<std::unique_ptr<GlobalVar>> merged;
    merged.reserve(module_->globals.size() + placed.size());
    std::size_t k = 0;
    for (std::size_t i = 0; i < module_->globals.size(); ++i) {
        while (k < placed.size() && placed[k].pos <= i) {
            merged.push_back(std::move(placed[k++].gv));
        }
        merged.push_back(std::move(module_->globals[i]));
    }
    while (k < placed.size()) merged.push_back(std::move(placed[k++].gv));
    module_->globals = std::move(merged);
}

// Ctor-running initializer for a class-typed object lowered outside
// any function body — a namespace-scope variable (`S g;` / `S g(5);`
// / `S g{5};` / `S g = 7;`) or a class's default member initializer
// (`struct C { R a{1}; };`, #680).
// Such an init is an EXPRESSION (the interp evaluates it with a
// nested machine on first access), so the statement-shaped
// `build_class_ctor_call_block` used for in-body var-decls doesn't
// fit; the ctor-running `Construct` shape does — `class_ref` +
// `callee` + a `var_ref` receiver slot makes the interp default-init
// the slot, run the ctor against `&slot` and yield it.
//
// Any ctor with an executable body is a candidate, matching the
// in-body rule — implicit and `= default` ctors carry memberwise
// bodies since #466, and those bodies are what makes a member's own
// ctor run (`struct A { B x; }; A g;` must construct `x`). Classes
// with no matching ctor (plain aggregates, declared-only ctors) fall
// back to the aggregate / generic-expression paths below.
IrNodePtr Lowerer::build_global_ctor_construct(
        const Node& site, TypePtr type,
        const std::vector<const Node*>& args, ConvInit init_ctx) {
    Class* cls = type ? type->class_def : nullptr;
    if (!cls) return nullptr;
    // Designated init keeps aggregate semantics ([dcl.init.aggr]/3), and so does `{{…}}`.
    if (!args.empty() && list_is_aggregate_elements(cls, site)) return nullptr;
    for (const Node* a : args) {
        if (a && a->kind == NodeKind::DesignatedInit) return nullptr;
    }
    std::vector<IrNodePtr> arg_irs;
    std::vector<TypePtr>   arg_types;
    for (const Node* a : args) {
        if (!a) return nullptr;
        // #1731 — a braced-init-list of two or more elements
        // list-initialises the parameter the pick chooses; it is built
        // against that parameter below (`build_deferred_brace_args`).
        // #1831 — `{}` too (`is_deferred_brace_arg`): `lower_expr`
        // answers null for it, which declined the whole route.
        if (is_deferred_brace_arg(*a)) {
            arg_types.push_back(nullptr);
            arg_irs.push_back(nullptr);
            continue;
        }
        IrNodePtr ir = lower_expr(*a);
        if (!ir || ir->kind == IrKind::Placeholder) return nullptr;
        // #1506 — same [expr.ref]/6.2 datum as the in-body route:
        // the member-access proof lives on the LOWERED value.
        arg_types.push_back(ctor_pick_arg_type(*a, ir->type,
                                               member_proof_of(ir.get(), *a)));
        arg_irs.push_back(std::move(ir));
    }
    // `S g = S(6);` / `S g = make();` — a same-class PRVALUE
    // initializer. [dcl.init]/16.6.1 constructs the object directly
    // in the variable, so the ctor that runs is the one inside the
    // initializer; routing it through a copy ctor here would undo
    // that guaranteed elision (and run a user copy ctor the standard
    // says never runs). An LVALUE source (`S g = other;`) does copy,
    // so keep those on the ctor path — the split is exactly the
    // lvalue-shaped IR kinds. `ctor_pick_arg_type` (#592) now wraps a
    // same-class PRVALUE arg's type in `Reference` too (its "prefer
    // the move ctor" signal for `pick_constructor`), so peel that one
    // level here before the same-class check — the switch below is
    // the real lvalue/prvalue discriminator, not the type's kind.
    TypePtr at0 = arg_types.empty() ? nullptr : arg_types[0];
    if (at0 && at0->kind == TypeKind::Reference) at0 = at0->pointee;
    if (arg_irs.size() == 1 && arg_irs[0]
        && at0 && at0->kind == TypeKind::Struct
        && at0->class_def == cls) {
        const auto built_by_funnel = [&] {
            const Node& src = args[0] ? *args[0] : site;
            return own_into(std::move(arg_irs[0]), type, src,
                            ConsumerKind::AssignRhs, SlotPolicy::ConsumerOwns)
                .as_value(*this, src);
        };
        switch (arg_irs[0]->kind) {
            case IrKind::VarRef:
            case IrKind::GlobalRef:
            case IrKind::FieldAccess:
            case IrKind::Subscript:
                break;                  // lvalue — copy-construct
            case IrKind::UnaryOp:
                if (arg_irs[0]->un_op == UnOp::Deref) break;
                // #3202 — `static_cast<M&&>(h1)` lowers to an `AddrOf`
                // typed `M&&`: an XVALUE, which names `h1` and is moved
                // from, never a prvalue whose result object is `h3`.
                if (ternary_arm_category(*arg_irs[0])
                    != TernaryArmCategory::PRValue)
                    break;
                return nullptr;
            case IrKind::Ternary:
                // #3184 — a class PRVALUE conditional every arm of which
                // the ownership funnel builds in one slot
                // (`same_class_prvalue`: a temporary `Construct`, a call,
                // an lvalue arm's copy, a throw — `struct NS { L m = c ?
                // L(2) : mk(3); L k = c ? s : mk(4); };`, `L g{c ? L(1) :
                // mk(2)};`): the arm it selects initialises the object
                // directly ([expr.cond]/7, [dcl.init.general]/16.6.1).
                // Declining it here left the generic tail to store the
                // conditional's VALUE: each arm built in a temporary of
                // its own and the object took that temporary's image
                // (`self != this`), an lvalue arm's image with no copy
                // constructor run, and `~L` ran on those images. It goes
                // to the funnel of a mem-initializer's constructing store
                // (`: m(c ? … : …)`, `ConsumerOwns`), which builds every
                // arm in the one slot the object's storage is lent to.
                if (same_class_prvalue(arg_irs, cls)) return built_by_funnel();
                // A GLVALUE conditional (`L p = c ? s1 : s2;`) names an
                // object: the pick below copies (or moves) from it, as a
                // declaration's does, where the tail stored its image.
                if (is_glvalue_ternary(*arg_irs[0])) break;
                return nullptr;
            default:
                // #3202 — only a PRVALUE's result object is the variable
                // ([dcl.init.general]/16.6.1). An XVALUE of the class
                // (`std::move(h1)`: a call returning `M&&`) is a glvalue
                // the constructor reads, as at block scope, where only
                // `same_class_prvalue` elides; declining it stored the
                // bitwise image of `h1` with no `M(M&&)` run.
                if (ternary_arm_category(*arg_irs[0])
                    != TernaryArmCategory::PRValue)
                    break;
                // `L m = (f(), L(2));` — its right operand is (above).
                if (comma_prvalue_tail(*arg_irs[0]) && same_class_prvalue(arg_irs, cls))
                    return built_by_funnel();
                return nullptr;         // prvalue — elide
        }
    }
    // #1092 — the SHARED selector, the same one the in-body var-decl
    // route runs (`select_init_ctor`, lower_class_init.cpp). This site
    // used to call the unfiltered `pick_constructor` directly: a third
    // copy of the selection with neither [over.match.copy]/1's explicit
    // filter nor the CB-72/#776 ctor-template rescue, so `V g = 5;` and
    // `struct H { V m = 5; };` beside `explicit V(int)` +
    // `template<class T> V(const T&)` crowned the explicit ctor while
    // every in-body and argument route picked the template.
    //
    // The #544 `allow_udc` leg: its conversion is run for real
    // by `maybe_convert_arg_via_ctor`, and this route used to be unable
    // to run it at all, because that funnel refused outright when
    // `current_fn_` is null — so crowning a ctor that needs a
    // user-defined conversion would have passed the argument
    // unconverted. #1251 removed that refusal (the builder emits one
    // self-contained `ExprBlock` and `commit_temp` already parks a
    // function-less temp with the module), so the leg is no longer
    // BLOCKED here. #1873 opens it: without it `O o(lam, 1);` at
    // namespace scope (the closure → function-pointer conversion, a
    // user-defined conversion scored only in that leg, after the
    // ctor-template leg) matched no constructor, while the same
    // declaration in a function body converted. The conversion runs in
    // the argument loop below, as on every other route.
    Node synth_holder;
    synth_holder.kind = NodeKind::ArgList;
    synth_holder.start_loc = site.start_loc;
    synth_holder.end_loc = site.end_loc;
    for (const Node* a : args) {
        if (a) synth_holder.children.push_back(deep_copy(*a));
    }
    const bool of_list = site.kind == NodeKind::InitList && args.size() == 1
        && site.children.size() == 1 && site.children[0].get() == args[0];
    const Node* const outer_holder = std::exchange(list_args_holder_, of_list ? &synth_holder : nullptr);
    InitCtorPick pick = select_init_ctor(cls, arg_types, arg_irs,
                                         synth_holder, site, init_ctx);
    list_args_holder_ = outer_holder;
    Function* ctor = pick.ctor;
    // #1071's diagnosis reaches the declared-object sites too: a global
    // or NSDMI whose only viable ctor is `explicit` is ill-formed, and
    // these are provable sites (unlike the operator paths b4814798's
    // withdrawal covered, since lifted), so report rather than fall
    // through to the aggregate path with a raw operand in a class slot.
    if (!ctor && pick.blocked_explicit) {
        report_blocked_explicit_init(site, cls);
    }
    // #1488 — the function-less twin of the in-body direct-init leg
    // (`build_class_ctor_call_block` / `build_class_init_prvalue`): no
    // constructor accepts a single operand of an UNRELATED class, so
    // `T`'s copy/move constructor through the operand's `operator T()`
    // is what is left ([over.match.ctor]). `struct H { V k{Str{6}}; };`
    // and `V g{s};` reached the aggregate refusal ("no constructor
    // claimed it"). `site` is the initialiser as written (an InitList
    // for braces), which is what the aggregate gate reads. Direct-init
    // only: the copy-init forms (`V g = s;`, `V m = s;`) are not
    // widened here.
    if (!ctor && !pick.blocked_explicit && init_ctx == ConvInit::Direct
        && arg_irs.size() == 1 && arg_irs[0]
        && direct_init_reaches_conversion_fn(cls, site)
        && convert_via_source_conversion_fn(arg_irs[0], type, site,
                                            ConvInit::Direct, args[0])) {
        return std::move(arg_irs[0]);
    }
    // A body is the callability signal (#466): user `CtorDef`s,
    // filled `= default`s and synthesized implicit ctors all carry
    // one; declared-only and deleted ctors never do. Without a body
    // the interp would trap on the call, so those shapes stay on the
    // default-init paths below.
    //
    // #1092 — one exception, the same one `emit_member_ctor_call`
    // carries (#564): a real `CtorDef` freshly minted by the
    // ctor-template rescue above has its body job still QUEUED, so
    // `ctor->body` is null right here and filled by the `lower_bodies`
    // resume that runs after this pass. Refusing it would drop the
    // very ctor this route just selected.
    if (!ctor) return nullptr;
    // #1271 — the DELETED best match. Declining silently here left the
    // initialisation to the aggregate leg below, which wrote the
    // elements into the fields positionally and RAN — `struct C { U
    // m_{7}; };` with `U(int) = delete` produced `{7, 0}` where clang
    // says "call to deleted constructor". Overload resolution already
    // crowned this ctor ([over.match.list] phase 2), so the program is
    // ill-formed and the site says so, through the same one report body
    // the ctor-call route and the ownership funnel use. Ahead of the
    // body gate below: a `= delete`d ctor is a body-less `CtorDecl`, so
    // that gate used to swallow it as "not callable" and the site went
    // silent.
    if (callable_select::is_deleted_function(ctor)) {   // #1337
        report_deleted_ctor_pick(site, *ctor);
        return nullptr;
    }
    report_inaccessible_ctor_pick(site, *ctor, cls);   // #2940
    if (!ctor->body) {
        if (!ctor->ast_back) return nullptr;
        const Node& cb = *ctor->ast_back;
        // #1106 (route 1 of #1095's hole) — a DECLARED-ONLY ctor
        // (`P(int, int);` defined in another TU, or never): declining
        // here made the caller DROP the initializer entirely — `P g(7,
        // 3);` at namespace scope ran with `g` zero-filled, worse than
        // the positional aggregate the var-decl route fell to. The
        // global's initializer is now the loud Placeholder the var-decl
        // route emits (#1095); a body-less `= default` keeps the bitwise
        // path and a deleted ctor its own report.
        if (callable_select::ctor_is_declared_only(ctor)) {
            return hard_placeholder(
                site, callable_select::declared_only_ctor_reason(cls, ctor));
        }
        if (cb.kind != NodeKind::CtorDef || cb.is_defaulted) return nullptr;
    }
    // #1731 — the deferred braced arguments, against the picked ctor's
    // parameters; a list no builder takes leaves this route as before.
    build_deferred_brace_args(arg_irs, args, *ctor);
    for (const auto& ir : arg_irs) {
        if (!ir || ir->kind == IrKind::Placeholder) return nullptr;
    }
    Variable* tmp = mint_temp(
        type, site, SlotPolicy::ModuleStatic,
        TempSpec{"__ginit_", /*numbered=*/true, /*is_temp=*/false});

    auto cn = make_node(IrKind::Construct, site);
    cn->class_ref = cls;
    cn->callee = ctor;
    cn->var_ref = tmp;
    cn->type = type;
    for (std::size_t i = 0; i < arg_irs.size(); ++i) {
        TypePtr pt = nullptr;
        const std::size_t pidx = i + 1;   // +1 for the synth `this`
        if (pidx < ctor->params.size()) {
            const Variable* p = ctor->params[pidx].get();
            if (p) pt = p->type;
        }
        // D3 (lower_byval.cpp) — one funnel: the `bind_ref` /
        // `to_rvalue` fork is `pass_arg`, which also gives a by-value
        // class parameter its D2 object. `src` is the ARGUMENT's own
        // node (`args[i]`), the only place the value category is
        // readable. NOTE: at namespace scope `mint_temp` parks the
        // temp in `Module::init_temps`, which nothing destroys today
        // (D5 §4) — a leak, not a use-after-free.
        if (pick.needs_conversion) {                      // #544 / #1873 / #1920
            convert_arg_for_udc_ctor(arg_irs[i], pt, site, args[i], ctor, pidx);
        }
        cn->children.push_back(
            pass_arg(std::move(arg_irs[i]), pt,
                     args[i] ? *args[i] : site));
    }
    append_ctor_default_args(*cn, *ctor, arg_irs.size());
    return cn;
}

// After bodies are lowered, walk the namespace-scope VarDecls
// again and lower their initializer expressions. Class-typed
// brace-init reuses the same machinery as in-body var-decls
// (`build_class_brace_init_block` — wrapped here to yield a
// plain rvalue rather than a Block of assigns; for V1 we just
// store the InitList as `Construct` if the type is a class).
void Lowerer::lower_global_dtors() {
    // Sized before the loop: nothing here adds a global, but the vector
    // is the module's and an index walk is the house pattern (#2201).
    const std::size_t n = module_->globals.size();
    for (std::size_t i = destroyed_globals_; i < n; ++i) {
        GlobalVar* gv = module_->globals[i].get();
        if (!gv || !gv->ast_back || !gv->type) continue;
        const Node& src = *gv->ast_back;
        // The destruction is part of the variable's own unit: a static
        // member instance's runs only when the member is used (on-use
        // units, as its initialiser).
        UnitScope global_unit(*this, UnitKey::global(gv), /*edge=*/false);
        auto global_lvalue = [&]() -> IrNodePtr {
            auto r = make_node(IrKind::GlobalRef, src);
            r->global_ref = gv;
            r->type = gv->type;
            return r;
        };
        IrNodePtr d;
        if (gv->type->kind == TypeKind::Array) {
            if (!array_element_needs_dtor_call(gv->type)) continue;
            auto base = global_lvalue();
            auto seq = make_node(IrKind::Block, src);
            emit_array_dtor_calls(*seq, *base, gv->type, src, nullptr, 0);
            if (!seq->children.empty()) d = std::move(seq);
        } else if (gv->type->kind == TypeKind::Struct && gv->type->class_def) {
            if (Function* dtor = find_dtor(gv->type->class_def))
                d = build_complete_destruction(gv->type->class_def, gv->type,
                                               dtor, global_lvalue, src);
        }
        if (d) module_->static_local_dtors.push_back({nullptr, std::move(d), nullptr, gv});
    }
    for (auto& d : extended_temp_dtors_) module_->static_local_dtors.push_back(std::move(d));
    extended_temp_dtors_.clear();
    destroyed_globals_ = n;
}

namespace {
// The slots an initializer's VALUE is computed in: the object it
// initializes, never one of its full-expression's temporaries to
// destroy. `prvalue_result_slot`'s walk, through both arms of a
// conditional (whichever one ran built the value).
void collect_init_result_slots(const IrNode& n, std::vector<const Variable*>& out) {
    switch (n.kind) {
        case IrKind::Construct:
        case IrKind::Materialize:
            if (n.var_ref) out.push_back(n.var_ref);
            return;
        case IrKind::ExprBlock:
        case IrKind::Block:
            if (!n.children.empty() && n.children.back())
                collect_init_result_slots(*n.children.back(), out);
            return;
        case IrKind::LValueToRValue:
            if (!n.children.empty() && n.children[0])
                collect_init_result_slots(*n.children[0], out);
            return;
        case IrKind::Ternary:
            for (std::size_t k = 1; k < n.children.size() && k < 3; ++k)
                if (n.children[k]) collect_init_result_slots(*n.children[k], out);
            return;
        case IrKind::VarRef:
            if (n.var_ref) out.push_back(n.var_ref);
            return;
        default:
            return;
    }
}
void collect_referenced_vars(const IrNode& n, std::vector<const Variable*>& out) {
    if (n.var_ref) out.push_back(n.var_ref);
    for (const auto& c : n.children)
        if (c) collect_referenced_vars(*c, out);
}
// The temporaries of an initializer's closed frame that get a
// destructor call: last created first, without the result slots, and
// only those the surviving IR uses — a route that lowered the
// initializer and then declined it leaves its slot registered here
// (nothing at namespace scope wrapped it in a speculative frame), and
// a destructor on a slot no surviving node fills would run on
// indeterminate storage (#1012).
std::vector<Variable*> init_temps_to_destroy(const std::vector<Variable*>& temps,
                                             const IrNode& root) {
    std::vector<const Variable*> result, used;
    collect_init_result_slots(root, result);
    collect_referenced_vars(root, used);
    std::vector<Variable*> rev;
    for (auto it = temps.rbegin(); it != temps.rend(); ++it)
        if (std::find(result.begin(), result.end(), *it) == result.end()
            && std::find(used.begin(), used.end(), *it) != used.end())
            rev.push_back(*it);
    return rev;
}
// Is `v` named where every evaluation of `n` gets to?
bool always_evaluates(const IrNode& n, const Variable* v) {
    if (n.var_ref == v) return true;
    const bool first_only = n.kind == IrKind::Ternary
        || (n.kind == IrKind::BinaryOp && (n.bin_op == BinOp::LogicalAnd || n.bin_op == BinOp::LogicalOr));
    for (const auto& c : n.children) {
        if (c && always_evaluates(*c, v)) return true;
        if (first_only) break;
    }
    return false;
}
// Does the initialiser `n` use the hidden array `arr`, itself or in an element
// of another such array? A route that declined leaves its array unused.
bool reads_list_array(const IrNode& n, const GlobalVar& arr) {
    if (n.kind == IrKind::GlobalRef && n.global_ref && n.global_ref->part_of_initializer
        && (n.global_ref == &arr || (n.global_ref->init && reads_list_array(*n.global_ref->init, arr))))
        return true;
    for (const auto& c : n.children)
        if (c && reads_list_array(*c, arr)) return true;
    return false;
}
}  // namespace

// Contract in lower_internal.h.
void Lowerer::end_list_array_temps(IrNode& init, const std::vector<Variable*>& temps,
                                   const Node& at, std::vector<IrNodePtr>& ends) {
    for (Variable* v : temps) v->is_static = true;
    IrNode* roots[1] = {&init};
    std::vector<Variable*> of_class;
    std::vector<IrNodePtr> dtors = emit_frame_temp_dtors(temps, roots, roots + 1, at, &of_class);
    std::unordered_map<Variable*, Variable*> flags;
    Function* saved_fn = current_fn_;
    current_fn_ = nullptr;
    flag_conditional_bound_temps(init, of_class, at, flags);
    current_fn_ = saved_fn;
    for (std::size_t i = 0; i < dtors.size(); ++i) {
        const auto f = flags.find(of_class[i]);
        if (f == flags.end()) {
            if (always_evaluates(init, of_class[i])) ends.push_back(std::move(dtors[i]));
            continue;
        }
        auto made = make_node(IrKind::VarRef, at);
        made->var_ref = f->second;
        made->type = f->second->type;
        auto body = make_node(IrKind::Block, at);
        body->children.push_back(std::move(dtors[i]));
        auto guarded = make_node(IrKind::If, at);
        guarded->children.push_back(to_rvalue(std::move(made)));
        guarded->children.push_back(std::move(body));
        ends.push_back(std::move(guarded));
    }
}

void Lowerer::lower_global_initializers() {
    // Hidden IL backing arrays created mid-loop land here first —
    // pushing into module_->globals while range-iterating it would
    // invalidate the loop. Flushed below.
    std::vector<std::unique_ptr<GlobalVar>> pending_il_globals;
    // L6 r3 — reset per iteration; read by the class-comparison
    // diagnostic to tell a real namespace-scope variable from a static
    // member / variable template instance ([temp.inst]/3: on use).
    struct CmpGlobalReset {
        GlobalVar*& g;
        ~CmpGlobalReset() { g = nullptr; }
    };
    CmpGlobalReset cmp_global_reset{cmp_current_global_};
    // #2201: lowering an initializer can discover a constexpr member
    // object. Its allocation stays stable when the globals vector grows.
    for (std::size_t i = lowered_globals_; i < module_->globals.size(); ++i) {
        GlobalVar* gv = module_->globals[i].get();
        cmp_current_global_ = gv;
        if (!gv || !gv->ast_back || gv->init || (reached_only_ && !reached_only_->reached(gv))) continue;
        // docs/design/on-use-units.md — the initialiser is the global's
        // unit (a static member instance's: on use, through GlobalRef).
        UnitScope global_unit(*this, UnitKey::global(gv), /*edge=*/false);
        struct RestoreScope {
            Scope*& slot;
            Scope* saved;
            ~RestoreScope() { slot = saved; }
        } restore_scope{current_scope_, current_scope_};
        if (auto it = constexpr_member_scopes_.find(gv);
            it != constexpr_member_scopes_.end() && it->second) {
            current_scope_ = it->second;
        } else if (const Declaration* var = access_declaration_of(*gv->ast_back);
                   var && var->owning_scope) {
            // Its names are looked up where it is declared, not in the last
            // body that was lowered ([basic.lookup.unqual]/4).
            current_scope_ = var->owning_scope;
        }
        global_init_scope_ = current_scope_;   // #2940
        // [class.temporary]/4 — the initializer is a full-expression,
        // and a temporary it creates is destroyed at its end, at
        // namespace scope as at block scope: `B g = mk(9);` with
        // `D mk(int)` and `struct D : B { ~D(); }` runs `~D` once, after
        // `B(B&&)` moved out of the temporary. Every route below fills
        // `gv->init` and `continue`s from a dozen places, so the frame is
        // RAII: it opens here, the routes' full-expression temporaries
        // register with it — a `Module::init_temps` slot through
        // `commit_temp` (`ginit_full_expr_`), a slot of the STALE
        // `current_fn_` this pass inherits (#1092) as in any function —
        // and the destructor at the end of the iteration turns them into
        // `gv->init_cleanup`, minus the slots the value is computed in
        // and the slots of a route that lowered and then declined
        // (`init_temps_to_destroy`). A consumer that adopts a prvalue's
        // slot revokes the registration (`unregister_temp`) as it does
        // in a function. The reference route closes it extending the
        // temporary it binds ([class.temporary]/6). Before, no frame was open,
        // so every such temporary was registered nowhere and destroyed
        // never (D5 §4).
        struct GlobalInitFrame {
            Lowerer& lw;
            GlobalVar* g;
            // The arrays behind the lists of the initializers so far.
            std::vector<std::unique_ptr<GlobalVar>>& arrays;
            std::size_t arrays_before;
            bool saved_flag;
            FullExprFrame frame;
            GlobalInitFrame(Lowerer& l, GlobalVar* gvar, std::vector<std::unique_ptr<GlobalVar>>& il)
                : lw(l), g(gvar), arrays(il), arrays_before(il.size()), saved_flag(l.ginit_full_expr_),
                  frame(l, FrameKind::FullExpr) {
                lw.ginit_full_expr_ = true;
            }
            GlobalInitFrame(const GlobalInitFrame&) = delete;
            GlobalInitFrame& operator=(const GlobalInitFrame&) = delete;
            // The reference route closes EXTENDING: a temporary its
            // lowering registers is destroyed only when #3141's proof
            // marks it unbound (`discarded_operand_temp`); the bound one
            // is extended ([class.temporary]/6).
            bool extend = false;
            void keep_extended(GlobalVar& of, const Node& at) {
                // Extended, so their storage must outlive this
                // evaluation's activation: static, as the reference
                // route's own temporaries are (#2175).
                std::vector<Variable*> kept = extend_aggregate_init_reference_temps(*of.init);
                for (Variable* v : extend_list_init_arrays(*of.init))
                    if (std::find(kept.begin(), kept.end(), v) == kept.end()) kept.push_back(v);
                for (Variable* v : kept) v->is_static = true;
                // They end at exit, after `g` and the last made first. One
                // in an arm of a conditional ends if the arm ran.
                std::unordered_map<Variable*, Variable*> flags;
                std::vector<Variable*> of_class;
                std::vector<IrNodePtr> ends;
                for (auto v = kept.rbegin(); v != kept.rend(); ++v)
                    if (IrNodePtr d = lw.emit_local_dtor_call(*v, at)) {
                        of_class.push_back(*v);
                        ends.push_back(std::move(d));
                    }
                if (!of_class.empty()) {
                    Function* saved_fn = lw.current_fn_;
                    lw.current_fn_ = nullptr;
                    lw.flag_conditional_bound_temps(*of.init, of_class, at, flags);
                    lw.current_fn_ = saved_fn;
                }
                for (std::size_t i = 0; i < ends.size(); ++i) {
                    const auto f = flags.find(of_class[i]);
                    if (f == flags.end() && !always_evaluates(*of.init, of_class[i])) continue;
                    lw.extended_temp_dtors_.push_back(
                        {nullptr, std::move(ends[i]), f == flags.end() ? nullptr : f->second, &of});
                }
            }
            ~GlobalInitFrame() {
                lw.ginit_full_expr_ = saved_flag;
                // #3141 — the reference route keeps the frame armed and
                // marks what the reference does not bind: only those die
                // with the initializer; the rest (the bound temporary)
                // leave the frame, registered nowhere, as when disarmed.
                if (extend && !lw.block_locals_.empty()) {
                    auto& list = lw.block_locals_.back();
                    list.erase(std::remove_if(list.begin(), list.end(),
                                              [](Variable* v) {
                                                  return !v || !v->discarded_operand_temp;
                                              }),
                               list.end());
                }
                if (!extend && g->init && g->init->kind != IrKind::Placeholder) {
                    keep_extended(*g, *g->ast_back);
                    // Those of the elements of an array behind a declared list
                    // end after the array.
                    if (callable_select::is_initializer_list_type(g->type))
                        for (std::size_t k = arrays.size(); k-- > arrays_before;)
                            if (arrays[k] && arrays[k]->init) keep_extended(*arrays[k], *g->ast_back);
                }
                std::vector<Variable*> temps = frame.close(extend);
                std::vector<std::pair<const GlobalVar*, IrNodePtr>> list_ends =
                    std::move(lw.global_list_arg_dtors_);
                lw.global_list_arg_dtors_.clear();
                if (!g->init || g->init->kind == IrKind::Placeholder) return;
                std::vector<IrNodePtr> dtors;
                std::vector<Variable*> rev = init_temps_to_destroy(temps, *g->init);
                if (!rev.empty()) {
                    IrNode* roots[1] = {g->init.get()};
                    dtors = lw.emit_frame_temp_dtors(rev, roots, roots + 1, *g->ast_back);
                }
                // Then the array of each list argument, the last made first, and
                // after it the temporaries of its elements' initializers. Those
                // are made in an evaluation of the array's own: static.
                for (std::size_t k = arrays.size(); k-- > arrays_before;) {
                    const GlobalVar* arr = arrays[k].get();
                    if (!arr || !arr->init || !reads_list_array(*g->init, *arr)) continue;
                    for (auto& [ended, d] : list_ends)
                        if (ended == arr && d) dtors.push_back(std::move(d));
                    lw.end_list_array_temps(*arr->init, init_temps_to_destroy(temps, *arr->init),
                                            *g->ast_back, dtors);
                }
                if (dtors.empty()) return;
                auto blk = lw.make_node(IrKind::Block, *g->ast_back);
                for (auto& d : dtors) blk->children.push_back(std::move(d));
                g->init_cleanup = std::move(blk);
            }
        } global_init_frame{*this, gv, pending_il_globals};
        // #2940 — a static data member's initializer is in the scope of
        // its class ([class.static.data]/3): access is judged from there.
        const auto member_it = static_member_access_scopes_.find(gv);
        std::optional<AccessContextScope> member_access;
        if (member_it != static_member_access_scopes_.end()) {
            member_access.emplace(*this, member_it->second);
        }
        const Node& vd = *gv->ast_back;
        // #3199 — a static member of a class-template instance is defined
        // only on use: not judged.
        const bool judge_default_init = !gv->declared_only
            && !gv->definition_on_use
            && gv->name.find('<') == std::string_view::npos;
        if (judge_default_init) {
            report_invalid_default_init(vd, gv->type, nullptr, true);
        }
        // (`T g({a, b});` is `T g{a, b};`.)
        const Node* const written = vd.children.size() >= 3 && vd.children[2]
            ? &initializer_of(gv->type && gv->type->kind == TypeKind::Struct
                                  ? gv->type->class_def : nullptr, *vd.children[2])
            : nullptr;
        // initializer_list global (`constexpr auto a = {1, 2};`,
        // #495) — must claim the InitList BEFORE the generic
        // class-typed paths: the ctor path never matches (the
        // (ptr, size) ctor is private and arity-mismatched) and the
        // aggregate path would slot elements into begin_/size_.
        if (gv->type && gv->type->kind == TypeKind::Struct
            && gv->type->class_def
            && written) {
            const Node& il_list = il_object_list(*written, gv->type);
            if (auto out = il_list.kind != NodeKind::InitList
                               ? nullptr
                               : build_global_il_init(*gv, il_list,
                                                pending_il_globals)) {
                gv->init = std::move(out);
                continue;
            }
        }
        // #929 — a namespace-scope container with an
        // `initializer_list` constructor: `std::vector<int> g =
        // {1,2,3};`. [over.match.list]/1 gives the IL ctor first
        // refusal on ANY brace list, and nothing below can express
        // that: `build_global_ctor_construct` asks
        // `pick_constructor` with the three elements as three
        // positional args, no vector ctor takes three ints, and the
        // aggregate fallback then writes them into the container's
        // OWN fields — `_data = 1`, `_size = &tmp` — with no
        // diagnostic and no trap. The block-scope route exists but
        // gates on `current_fn_`, since every one of its builders
        // parks the backing array and the IL object in the enclosing
        // function's locals; at namespace scope there is none, so
        // this route parks both as hidden GLOBALS instead, exactly as
        // the #495 IL-global path already does.
        if (gv->type && gv->type->kind == TypeKind::Struct
            && gv->type->class_def
            && written && written->kind == NodeKind::InitList) {
            const Node& il = *written;
            // Designated init keeps aggregate semantics
            // ([dcl.init.aggr]/3) and is never list-initialisation.
            bool designated = false;
            for (const auto& c : il.children) {
                if (c && c->kind == NodeKind::DesignatedInit) {
                    designated = true;
                    break;
                }
            }
            // #932 — through the SHARED predicate. This site used to
            // pair `pick_il_constructor` with its own copy of the
            // element probe and `il_elems_convertible`, i.e. a second
            // spelling of the rules `select_il_ctor` exists to hold.
            // #1251 retired the `at_global_scope` flag it was given
            // then: phase 1 never depended on where the list sits,
            // only on the list and the class — the STORAGE question
            // belongs to the builder chosen below.
            Class* il_cls = nullptr;
            Function* il_ctor =
                designated ? nullptr
                           : select_il_ctor(gv->type->class_def, il,
                                            /*arg_types=*/nullptr, il_cls);
            if (il_ctor && il_cls && il_ctor->body) {
                if (auto out = build_global_il_ctor_construct(
                        gv->type, il, il_ctor, il_cls, pending_il_globals)) {
                    gv->init = std::move(out);
                    continue;
                }
            }
        }
        // Class-typed globals get first refusal on the ctor path —
        // including the no-initializer form, which the generic
        // paths below skip entirely (`S g;` used to leave a
        // user-written default ctor unrun).
        if (gv->type && gv->type->kind == TypeKind::Struct
            && gv->type->class_def) {
            const Node* init = written;
            std::vector<const Node*> args;
            bool try_ctor = true;
            // #1092 — `S g = e;` is COPY-initialisation: the
            // `default:` arm below is exactly that shape, and
            // [over.match.copy]/1 keeps `explicit` ctors out of its
            // candidate set. The parenthesised and braced forms stay
            // direct-init.
            ConvInit init_ctx = ConvInit::Direct;
            if (init) {
                switch (init->kind) {
                    case NodeKind::InitList:
                    case NodeKind::ParenExpr:
                        for (const auto& c : init->children) {
                            if (c) args.push_back(c.get());
                        }
                        break;
                    case NodeKind::ParenGroup:
                        // `S g(1, 2)` folds its args under an ArgList.
                        for (const auto& c : init->children) {
                            if (!c) continue;
                            if (c->kind != NodeKind::ArgList) {
                                try_ctor = false;
                                break;
                            }
                            for (const auto& a : c->children) {
                                if (a) args.push_back(a.get());
                            }
                        }
                        break;
                    default:
                        args.push_back(init);   // copy-init `S g = e;`
                        init_ctx = ConvInit::Copy;
                        break;
                }
            }
            if (init && init->kind == NodeKind::InitList && init->children.empty()
                && empty_list_builds_elements(gv->type->class_def))
                try_ctor = false;
            if (try_ctor) {
                if (auto out = build_global_ctor_construct(
                        init ? *init : vd, gv->type, args, init_ctx)) {
                    gv->init = std::move(out);
                    continue;
                }
            }
            // #1831 — C++20 [dcl.init.general]/16.6.2.2 (P0960): the
            // PARENTHESISED form of an aggregate with no constructor
            // chosen is aggregate initialisation from the argument
            // list, `A g(1, {2, 3})` ≡ `A g{1, {2, 3}}` — the brace arm
            // below, fed the ArgList (the block-scope route's
            // `paren_aggregate`, lower_stmt.cpp). Before this the
            // generic tail stored the first element only.
            if (try_ctor && init && gv->type->class_def->is_aggregate()) {
                const Node* holder = nullptr;
                if (init->kind == NodeKind::ParenExpr) {
                    holder = init;
                } else if (init->kind == NodeKind::ParenGroup
                           && init->children.size() == 1
                           && init->children[0]
                           && init->children[0]->kind
                                  == NodeKind::ArgList) {
                    holder = init->children[0].get();
                }
                if (holder) {
                    if (auto out = lower_class_construct(
                            *holder, gv->type->class_def, gv->type)) {
                        gv->init = std::move(out);
                        continue;
                    }
                }
            }
        }
        if (!written) {
            // [dcl.init.general]/7.2 — a default-initialised array of a
            // class with a constructor to run constructs every element
            // (`E g[2];` left them zero, never constructed): the same
            // value builder an initializer list's unreached tail uses.
            TypePtr inner = gv->type;
            while (inner && inner->kind == TypeKind::Array) inner = inner->array.elem;
            if (gv->type && gv->type->kind == TypeKind::Array && inner
                && inner->kind == TypeKind::Struct && inner->class_def
                && class_needs_ctor_call(inner->class_def, 0)) {
                std::size_t none = 0;
                gv->init = build_array_value(synth_empty_init_list(vd), none,
                                             gv->type, vd);
            }
            if (judge_default_init
                && (!gv->init || gv->init->kind == IrKind::Placeholder)) {
                report_invalid_default_init(vd, gv->type, nullptr, false);
            }
            continue;
        }
        const Node& init_ast = *written;
        const auto no_object = [&] {
            const std::string cls = std::string(gv->type->class_def->name) + "'";
            return hard_placeholder(*vd.children[2], gv->type->class_def->is_aggregate()
                                        ? "the list does not fit the elements of '" + cls
                                        : "no constructor is known to take the list of '" + cls);
        };
        // Class-type aggregate init via brace-init list: emit a
        // `Construct` with each element as a child so the interp
        // materialises a ValueList directly. `lower_class_construct`
        // is the shared builder — it owns the brace-elision rule
        // ([dcl.init.aggr]/16, a single own array member swallows a
        // flat list), designated-initializer slotting and the nested
        // brace-list recursion (#272). It returns null when a member
        // needs a real ctor call, in which case the global keeps its
        // zero value, same as the generic fallback below.
        if (gv->type
            && gv->type->kind == TypeKind::Struct
            && gv->type->class_def
            && init_ast.kind == NodeKind::InitList) {
            if (auto out = lower_class_construct(
                    init_ast, gv->type->class_def, gv->type)) {
                gv->init = std::move(out);
            } else if (written != vd.children[2].get()) {
                gv->init = no_object();
            }
            continue;
        }
        // Array-type aggregate init via brace-init list: same
        // `Construct` shape but with `class_ref == nullptr` —
        // the tree-interp's Construct branch fills a ValueList
        // from the children in declaration order. Used for
        // namespace-scope `constexpr int arr[3] = {1, 2, 3};` so
        // the global cell holds the array's element values.
        // #1205 — namespace-scope `char g[4] = "abc";`. The global
        // cell holds a VALUE, so the literal becomes the element list
        // here rather than the per-element `Assign`s the local
        // `char a[4] = "abc"` emits; both come off one decoder. Before
        // this the generic tail below stored the `StringConst` pointer
        // and `g[0]` trapped ("Subscript base isn't an array value").
        if (const Node* str_lit =
                string_lit_for_array_init(init_ast, gv->type)) {
            gv->init = build_string_lit_array_value(*str_lit, gv->type);
            continue;
        }
        if (gv->type
            && gv->type->kind == TypeKind::Array
            && init_ast.kind == NodeKind::InitList) {
            // #924 / #1046 (element through the ownership funnel) and
            // [dcl.init.aggr]/16 (brace elision into an array element):
            // `build_array_value`.
            std::size_t clause_pos = 0;
            auto out = build_array_value(init_ast, clause_pos, gv->type, init_ast);
            gv->init = std::move(out);
            continue;
        }
        // Generic init: lower as a regular expression. Reference-
        // typed globals would need `bind_ref` plumbing — V1
        // accepts the simple value-init path only. Drop the init
        // when lowering produces a Placeholder — the global then
        // defaults to its zero value, which is the right answer
        // for cases like `int _t = (compile_time_metafunction(), 0);`
        // where the comma-expr has a side effect at compile time
        // and the runtime value doesn't matter.
        // #690 — the global's declared type is the [over.over]
        // target, same as at the local-var site in `lower_var_decl`:
        // `int (*gp)(double) = f;` picks the matching overload.
        // #2175 — a namespace-scope REFERENCE binds exactly as a
        // block-scope one does (`lower_var_decl`'s `is_ref` leg): its
        // cell holds the referent's ADDRESS, which the interpreter's
        // `GlobalRef` arms follow like `VarRef`'s. The value route
        // below stored a COPY of the referent (`LValueToRValue`), so
        // `S g; S& r = g; r.v = 3;` wrote into the copy and left `g`
        // unchanged. A prvalue initialiser materialises (`bind_ref`'s
        // own fallback) into a temporary whose lifetime is the
        // reference's ([class.temporary]/6) — static storage: the
        // initialiser is lowered with NO current function, so every
        // temporary it mints is a namespace-scope one
        // (`Module::init_temps`, never one of the STALE body job's
        // locals, #1092), and those slots are marked static so the
        // interpreter keeps them in the stable Shared cells instead of
        // the nested evaluation's env. A temporary the full-expression
        // would destroy is leaked instead, as every namespace-scope
        // temporary already is (D5 §4).
        if (gv->type && gv->type->kind == TypeKind::Reference) {
            // #3141 — still armed (its temporaries register with the
            // frame), but closing EXTENDING: only a temporary
            // `mark_temps_the_reference_does_not_bind` proves unbound —
            // `int& gi = (S(9), gx);`'s `S(9)`, an argument — is destroyed
            // at the end of the initializer ([class.temporary]/4).
            global_init_frame.extend = true;
            const std::size_t temps_before = module_->init_temps.size();
            Function* saved_fn = current_fn_;
            current_fn_ = nullptr;
            IrNodePtr bound;
            {
                TargetTypeScope tts(*this, gv->type);
                bound = reference_list_temporary(init_ast, gv->type, class_reference_decl_type(vd), vd);
                if (!bound) bound = lower_expr(init_ast);
            }
            if (bound && bound->kind != IrKind::Placeholder) {
                bound = convert_to_lvalue_of(std::move(bound), gv->type, vd,
                                             init_ast.kind == NodeKind::ParenExpr ? ConvInit::Direct
                                                                                  : ConvInit::Copy,
                                             init_ast);
                bound = apply_user_conversion(std::move(bound), gv->type,
                                              vd, ConvInit::Copy,
                                              &init_ast, /*dst_decl=*/&vd);
                // wave-d10 — `S&& g = Cv{13};`: a reference to an
                // unrelated class binds the conversion's result.
                bound = convert_for_class_reference(
                    std::move(bound), gv->type, vd,
                    init_ast.kind == NodeKind::ParenExpr
                            || init_ast.kind == NodeKind::InitList
                        ? ConvInit::Direct : ConvInit::Copy,
                    &init_ast);
                bound = bind_ref(std::move(bound), gv->type, init_ast,
                                 RefBind::Initialise, declared_type_node(&vd));
            }
            current_fn_ = saved_fn;
            // `c ? W{D{1}, D{2}}.a : D{3}`: the arm copies the member, and
            // nothing here destroys the `W` where the initializer ends. Its
            // `D{1}` then stays a static slot, which the interpreter stops
            // at, rather than have the program run without `~W`.
            bool owner_not_destroyed = false;
            for (Variable* owner : conditional_member_owners(bound.get()))
                if (emit_local_dtor_call(owner, vd)) owner_not_destroyed = true;
            for (std::size_t t = temps_before;
                 t < module_->init_temps.size(); ++t) {
                Variable* tmp = module_->init_temps[t].get();
                // An object another one is built out of (`W{D{8}, 9}`'s
                // `D{8}`) keeps the slot its reader lends it.
                if (!tmp || (tmp->relocated_by_read && !owner_not_destroyed))
                    continue;
                tmp->is_static = !gv->is_thread_local || tmp->relocated_by_read;
                tmp->is_thread_local = gv->is_thread_local && !tmp->relocated_by_read;
            }
            if (bound && bound->kind != IrKind::Placeholder
                && !block_locals_.empty()) {
                mark_temps_the_reference_does_not_bind(bound.get(),
                                                       block_locals_.back());
                // Those end with the initializer, in its own activation, which
                // knows whether an arm of a conditional made them.
                for (std::size_t t = temps_before; t < module_->init_temps.size(); ++t)
                    if (Variable* tmp = module_->init_temps[t].get(); tmp && tmp->discarded_operand_temp)
                        tmp->is_static = tmp->is_thread_local = false;
            }
            // #1106 — a HARD Placeholder is kept, as below.
            if (bound && (bound->kind != IrKind::Placeholder
                          || bound->int_value == 1)) {
                gv->init = std::move(bound);
            }
            // #3228 — [class.temporary]/6 with [basic.start.term]/3: the
            // temporary the reference binds lives as long as the
            // reference, so it is destroyed at exit, in the reverse order
            // of completed construction, filed under the reference as a
            // block-scope `static` reference's is (#2175,
            // `wrap_static_local_once`). `const D& r = D{1}; D o{2};`
            // runs `~D` on `o` and then on `r`'s object; before, the
            // bound temporary was registered nowhere and never destroyed.
            // One bound in an arm of a conditional (`flag ? S{1} : S{2}`)
            // was built only when that arm ran, which its flag records
            // (`flag_conditional_bound_temps`). A thread_local reference's
            // temporaries are its thread's, destroyed at the thread's exit.
            if (gv->init && gv->init->kind != IrKind::Placeholder) {
                std::vector<Variable*> exit_temps;
                std::vector<IrNodePtr> exit_dtors;
                std::vector<Variable*> living = extend_reference_init_temps(gv->init.get());
                std::reverse(living.begin(), living.end());
                for (Variable* tmp : living) {
                    bool minted = false;
                    for (std::size_t t = temps_before;
                         t < module_->init_temps.size(); ++t)
                        if (module_->init_temps[t].get() == tmp) { minted = true; break; }
                    if (!minted || !tmp->type) continue;
                    if (IrNodePtr d = emit_local_dtor_call(tmp, vd)) {
                        exit_temps.push_back(tmp);
                        exit_dtors.push_back(std::move(d));
                    }
                }
                std::unordered_map<Variable*, Variable*> flags;
                current_fn_ = nullptr;
                flag_conditional_bound_temps(*gv->init, exit_temps, vd, flags);
                current_fn_ = saved_fn;
                for (std::size_t t = 0; t < exit_temps.size(); ++t) {
                    auto f = flags.find(exit_temps[t]);
                    module_->static_local_dtors.push_back(
                        {nullptr, std::move(exit_dtors[t]),
                         f == flags.end() ? nullptr : f->second, gv});
                }
            }
            continue;
        }
        IrNodePtr init_ir;
        {
            TargetTypeScope tts(*this, gv->type);
            init_ir = lower_expr(init_ast);
        }
        // #2183 — the same closure conversion gate as local initialization.
        if (IrNodePtr fp = closure_to_fn_ptr_arg(init_ir, gv->type, init_ast)) {
            init_ir = std::move(fp);
        }
        // #1914 — a CLASS initialiser (`double gd = CI();` with
        // `operator int()`, `long long g = C{1};`, an out-of-line
        // `double S::d = CI();`, and a class destination the constructor
        // route above declined, `B g = A{};` through `operator B()`) runs
        // its conversion function through the one emitter, exactly as
        // `lower_var_decl`'s block-scope route does (same Direct / Copy
        // reading of the initialiser's form, [over.match.conv]/1); the
        // raw object used to be stored into the cell ("byte store: not a
        // floating value", "a A value stored into an object of type B").
        if (init_ir && init_ir->kind != IrKind::Placeholder) {
            const ConvInit g_ctx = (init_ast.kind == NodeKind::ParenExpr
                                    || init_ast.kind == NodeKind::InitList)
                                       ? ConvInit::Direct : ConvInit::Copy;
            init_ir = apply_user_conversion(std::move(init_ir), gv->type, vd,
                                            g_ctx, &init_ast, /*dst_decl=*/&vd);
        }
        // #1834 #1862 — `float g = 0.1;` / `double gd = 3;` / `bool gb
        // = 7;` / an out-of-line static data member (`float S::s =
        // 0.1;`): the variable's implicit arithmetic conversion,
        // through its one producer.
        auto ir = to_rvalue(std::move(init_ir));
        if (ir && ir->kind != IrKind::Placeholder) {
            ir = promote_integral_if_needed(gv->type, std::move(ir), init_ast);
        }
        // #1106 — a HARD Placeholder (`hard_placeholder`) is kept: `P g
        // = P(7, 3);` on a declared-only ctor must trap at startup, not
        // zero-fill.
        if (ir && (ir->kind != IrKind::Placeholder || ir->int_value == 1)) {
            gv->init = std::move(ir);
        }
        // `T g({…});` of a class none of whose constructors is known to take the list.
        const bool lone_list = init_ast.kind == NodeKind::ParenExpr && init_ast.children.size() == 1
            && init_ast.children[0] && init_ast.children[0]->kind == NodeKind::InitList;
        const Type* made = gv->init ? gv->init->type : nullptr;
        if (made && made->kind == TypeKind::Reference) made = made->pointee;
        if (lone_list && gv->type && gv->type->kind == TypeKind::Struct && gv->type->class_def
            && (!made || made->kind != TypeKind::Struct)) gv->init = no_object();
    }
    for (auto& p : pending_il_globals) {
        module_->globals.push_back(std::move(p));
    }
    lowered_globals_ = module_->globals.size();
}

// [basic.start.static]/2 + [basic.start.dynamic]/2 — a namespace-scope
// variable whose initialiser is NOT a constant expression is
// zero-initialised first and dynamically initialised in definition
// order, so an EARLIER global's initialiser reading it sees zero
// (`int g = S::n; int S::n = next();` — g == 0). The backend's
// first-read route answers "already initialised" for every global,
// which is right for a constant-initialised one (static init happens
// before any dynamic init) and wrong for a dynamic one. This decides
// which is which — ONE-SIDED, like the validators: only an initialiser
// that PROVABLY is not a constant expression is stamped, i.e. one that
// directly calls a user-provided function or constructor declared
// neither `constexpr` nor `consteval` ([expr.const]/5.2). Implicit and
// defaulted special members and closure call operators are implicitly
// constexpr when eligible, intrinsics are the library's own, and
// anything else unproven keeps today's route.
namespace {
bool class_is_closure(const Class* c);   // defined below

// The truth value of a condition this walk can decide without
// evaluating anything: a literal, a `!` / conversion of one, or a
// `&&` / `||` whose deciding operand is one. Undecided -> nullopt.
std::optional<bool> ir_constant_truth(const IrNode& n) {
    switch (n.kind) {
        case IrKind::BoolConst: return n.bool_value;
        case IrKind::IntConst:  return n.int_value != 0;
        case IrKind::MemberOffsetConst: return true;   // `&C::m` is never null
        case IrKind::Convert:
            if (n.children.size() == 1 && n.children[0]) {
                return ir_constant_truth(*n.children[0]);
            }
            return std::nullopt;
        case IrKind::UnaryOp:
            if (n.un_op == UnOp::LogicalNot && n.children.size() == 1
                && n.children[0]) {
                if (auto v = ir_constant_truth(*n.children[0])) return !*v;
            }
            return std::nullopt;
        case IrKind::BinaryOp: {
            if (n.children.size() != 2 || !n.children[0] || !n.children[1]) {
                return std::nullopt;
            }
            if (n.bin_op != BinOp::LogicalAnd && n.bin_op != BinOp::LogicalOr) {
                return std::nullopt;
            }
            const bool is_and = n.bin_op == BinOp::LogicalAnd;
            auto l = ir_constant_truth(*n.children[0]);
            if (!l) return std::nullopt;
            if (*l != is_and) return *l;          // short-circuited
            return ir_constant_truth(*n.children[1]);
        }
        default:
            return std::nullopt;
    }
}

// `dynamic` holds every global already proven dynamically initialised
// (any ordering): READING one is not a constant expression either
// ([expr.const]/5.9 — its lifetime began outside the evaluation and it
// is not usable in constant expressions), so the reader is dynamic too.
// Only what is EVALUATED counts: the untaken arm of a decided `?:` and
// the short-circuited operand of a decided `&&` / `||` never run; an
// undecided condition keeps only the condition itself in the verdict
// (one-sided — an unproven arm never stamps).
// A callee PROVEN not constexpr: a function the program declared
// itself, whose own declaration we read and found neither `constexpr`
// nor `consteval` ([expr.const]/5.2 — then no call to it is a constant
// expression). One-sided BY CALLEE KIND: `Function::is_constexpr` is
// only as complete as its producers, so every kind whose constexpr-ness
// is implicit or read off a pattern is UNDECIDED, never "dynamic":
// implicitly-declared / `= default` special members ([class.default.
// ctor]/4, [class.copy.ctor]/12), closure call operators
// ([expr.prim.lambda.closure]/5), synthesised members such as
// inheriting constructors (their `ast_back` is the class, not a
// declarator), and every TEMPLATE specialisation (`instance_roots`:
// function, constructor, conversion and operator templates alike — the
// specialisation's tree has no modifier list of its own), intrinsics.
bool callee_proven_non_constexpr(
        const Function& f,
        const std::unordered_set<const Node*>& instance_roots) {
    if (f.is_constexpr || f.is_consteval || f.is_intrinsic_stub) return false;
    if (f.implicitly_declared || f.defaulted_out_of_line) return false;
    if (f.owning_class && class_is_closure(f.owning_class)) return false;
    const Node* a = f.ast_back;
    if (!a || a->is_defaulted || semantics::is_implicitly_constexpr(*a)) return false;
    if (a->kind != NodeKind::FuncDef && a->kind != NodeKind::FuncDecl
        && a->kind != NodeKind::CtorDef && a->kind != NodeKind::CtorDecl) {
        return false;
    }
    if (instance_roots.count(a)) return false;
    return true;
}

bool init_is_provably_dynamic(
        const IrNode& n,
        const std::unordered_set<const GlobalVar*>& dynamic,
        const std::unordered_set<const Node*>& instance_roots,
        bool under_addr_of = false) {
    if ((n.kind == IrKind::Call || n.kind == IrKind::Construct)
        && n.callee && callee_proven_non_constexpr(*n.callee, instance_roots)) {
        return true;
    }
    if (n.kind == IrKind::GlobalRef) {
        return !under_addr_of && n.global_ref && dynamic.count(n.global_ref);
    }
    if (n.kind == IrKind::Ternary && n.children.size() == 3
        && n.children[0]) {
        if (init_is_provably_dynamic(*n.children[0], dynamic, instance_roots)) return true;
        auto t = ir_constant_truth(*n.children[0]);
        if (!t) return false;
        const IrNode* arm = n.children[*t ? 1 : 2].get();
        return arm && init_is_provably_dynamic(*arm, dynamic, instance_roots);
    }
    if (n.kind == IrKind::BinaryOp
        && (n.bin_op == BinOp::LogicalAnd || n.bin_op == BinOp::LogicalOr)
        && n.children.size() == 2 && n.children[0]) {
        if (init_is_provably_dynamic(*n.children[0], dynamic, instance_roots)) return true;
        auto l = ir_constant_truth(*n.children[0]);
        const bool is_and = n.bin_op == BinOp::LogicalAnd;
        if (!l || *l != is_and) return false;     // undecided / skipped
        return n.children[1]
            && init_is_provably_dynamic(*n.children[1], dynamic,
                                        instance_roots);
    }
    const bool addr = n.kind == IrKind::UnaryOp && n.un_op == UnOp::AddrOf;
    for (const auto& c : n.children) {
        if (c && init_is_provably_dynamic(*c, dynamic, instance_roots, addr)) {
            return true;
        }
    }
    return false;
}
}  // namespace

void Lowerer::stamp_ordered_dynamic_init() {
    // Fixpoint: a global's verdict can depend on a LATER one it reads.
    std::unordered_set<const GlobalVar*> dynamic;
    std::unordered_set<const Node*> instance_roots;
    for (const auto& inst : reg_.entries()) {
        if (inst && inst->tree) instance_roots.insert(inst->tree.get());
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (auto& gv : module_->globals) {
            if (!gv || !gv->init || gv->is_thread_local || gv->is_constexpr
                || dynamic.count(gv.get())) {
                continue;
            }
            // `int& r = g;` binds an address — a constant initialiser.
            if (gv->type && gv->type->kind == TypeKind::Reference
                && gv->init->kind == IrKind::GlobalRef) {
                continue;
            }
            // The full-expression ends with its temporaries' destructor
            // calls (`init_cleanup`): a non-constexpr one makes the
            // initializer no constant expression ([expr.const]/10).
            if (init_is_provably_dynamic(*gv->init, dynamic, instance_roots)
                || (gv->init_cleanup
                    && init_is_provably_dynamic(*gv->init_cleanup, dynamic,
                                                instance_roots))) {
                dynamic.insert(gv.get());
                changed = true;
            }
        }
    }
    for (auto& gv : module_->globals) {
        if (!gv) continue;
        gv->ordered_dynamic_init = gv->init_ordered && dynamic.count(gv.get());
    }
}

// `Function::never_constant`.
void Lowerer::stamp_run_time_functions(const Node& root) {
    std::unordered_set<const Node*> library;
    const std::function<void(const Node&)> collect = [&](const Node& n) {
        if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::FuncDecl
            || n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl || n.kind == NodeKind::VarDecl) library.insert(&n);
        for (const auto& c : n.children)
            if (c) collect(*c);
    };
    for (const auto& c : root.children)
        if (c && c->kind == NodeKind::NamespaceDecl && !c->children.empty() && c->children[0]
            && c->children[0]->text == "std") collect(*c);
    std::unordered_set<const Node*> instance_roots;
    for (const auto& inst : reg_.entries()) {
        if (!inst || !inst->tree) continue;
        instance_roots.insert(inst->tree.get());
        if (inst->decl && belongs_to_std(*inst->decl)) collect(*inst->tree);
    }
    // `std::allocator<T>::allocate` calls `::operator new`, and a constant expression may call it
    // ([expr.const]/10).
    const auto allocates = [](const Function& f) {
        return !f.owning_class && (f.name.rfind("operator new", 0) == 0 || f.name.rfind("operator delete", 0) == 0);
    };
    for (const auto& f : module_->functions)
        f->never_constant = callee_proven_non_constexpr(*f, instance_roots) && !library.count(f->ast_back)
                            && !allocates(*f);
    for (const auto& g : module_->globals)
        g->never_constant = !g->is_constexpr && !g->maybe_constexpr && !g->part_of_initializer && g->ast_back
                            && semantics::is_run_time_variable(*g->ast_back) && !library.count(g->ast_back)
                            && g->name.substr(0, 2) != "__";
}

void Lowerer::synthesize_implicit_destructors() {
    // `module_->functions` and `cls->methods` get mutated below, so
    // capture the current class set up-front (the loop only adds
    // Functions, not Classes, but we keep this defensive).
    for (const auto& cls : module_->classes) {
        if (!cls) continue;
        bool has_user_dtor = false;
        for (Function* m : cls->methods) {
            if (m && m->is_destructor
                && m->owning_class == cls.get()) {
                has_user_dtor = true;
                break;
            }
        }
        if (has_user_dtor) continue;

        auto fn = std::make_unique<Function>();
        std::string buf = "~";                  // #1037: the spelled
        buf.append(cls->leaf);                  // name, as the
        fn->name = st_.intern(buf);             // user-written dtor above.
        fn->return_type = module_->types.void_t();
        fn->is_destructor = true;
        fn->noexcept_unwritten = true;   // #2633: implicitly declared
        fn->owning_class = cls.get();
        fn->start_loc = cls->start_loc;
        fn->ast_back = cls->ast_back;

        auto this_var = std::make_unique<Variable>();
        this_var->name = st_.intern("this");
        this_var->type = module_->types.pointer_to(
            module_->types.struct_of(cls.get()));
        this_var->start_loc = cls->start_loc;
        this_var->ast_back = cls->ast_back;
        fn->params.push_back(std::move(this_var));

        // Empty body — member destruction is patched in later. A
        // non-null body distinguishes "implicit dtor, callable" from
        // "declaration only, not callable".
        if (cls->ast_back) {
            fn->body = make_node(IrKind::Block, *cls->ast_back);
        }

        cls->methods.push_back(fn.get());
        module_->functions.push_back(std::move(fn));
    }
    decide_implicit_destructor_exception_specs();
}

namespace {

// #2633 — [except.spec]/8: the exception specification of a destructor
// with no noexcept-specifier is potentially-throwing if and only if
// the destructor of one of its potentially constructed subobjects is
// ([special]/7: the non-static data members, an array member's
// elements, the direct non-virtual bases and the virtual bases). A
// subobject class without a destructor in hand reads non-throwing.
bool destructor_nothrow(Class* cls, std::unordered_map<const Class*, bool>& memo,
                        int depth) {
    if (!cls || depth > 64) return true;
    if (auto it = memo.find(cls); it != memo.end()) return it->second;
    Function* d = nullptr;
    for (Function* m : cls->methods)
        if (m && m->is_destructor && m->owning_class == cls) { d = m; break; }
    if (!d || !d->noexcept_unwritten) {
        const bool v = !d || d->is_noexcept;
        memo[cls] = v;
        return v;
    }
    memo[cls] = true;   // a cycle (none in a valid program) reads non-throwing
    bool nothrow = true;
    for (std::size_t i = 0; nothrow && i < cls->fields.size(); ++i) {
        if (i < cls->field_origin.size() && cls->field_origin[i] != cls) continue;
        TypePtr ft = cls->fields[i].type;
        while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
        if (ft && ft->kind == TypeKind::Struct && ft->class_def)
            nothrow = destructor_nothrow(ft->class_def, memo, depth + 1);
    }
    for (std::size_t i = 0; nothrow && i < cls->bases.size(); ++i)
        if (!(i < cls->base_is_virtual.size() && cls->base_is_virtual[i]))
            nothrow = destructor_nothrow(cls->bases[i], memo, depth + 1);
    for (std::size_t i = 0; nothrow && i < cls->virtual_subobjects.size(); ++i)
        nothrow = destructor_nothrow(cls->virtual_subobjects[i], memo, depth + 1);
    memo[cls] = nothrow;
    d->is_noexcept = nothrow;
    return nothrow;
}

}  // namespace

// #2633 — every class has its destructor now (user-declared or
// synthesized): decide the exception specification of each one that
// has no noexcept-specifier. A throw escaping a non-throwing one calls
// std::terminate ([except.terminate]/(1.5) — the interpreter's
// `FActivation` check on `Function::is_noexcept`).
void Lowerer::decide_implicit_destructor_exception_specs() {
    std::unordered_map<const Class*, bool> memo;
    for (const auto& cls : module_->classes)
        if (cls) (void)destructor_nothrow(cls.get(), memo, 0);
}

namespace {

// #466 helpers — special-member classification for the synthesis
// pass below.

// Conservative "single ctor param is a (possibly unlowered)
// self-class reference" test: a positive classifies the ctor as
// copy- or move-like, which SUPPRESSES implicit copy/move
// synthesis. Errs toward positives (an unlowered
// `Reference(nullptr)` — the CB-180 self-ref shape — counts) so
// a user copy ctor we fail to recognise can never be shadowed by
// a synthesized duplicate.
bool ctor_param_is_selfref(const Variable& pv, const Class* cls);
// The same for a whole constructor: may it be a copy or move constructor of
// `cls`, its other parameters having default arguments (#3319)?
bool ctor_may_copy_or_move(const Function& m, const Class* cls) {
    // A specialization of a constructor template never is one ([class.copy.ctor]/1).
    return !m.is_template_instance && m.params.size() >= 2 && m.params[1]
        && ctor_param_is_selfref(*m.params[1], cls)
        && callable_select::ctor_accepts_arity(m, 1);
}
bool ctor_param_is_selfref(const Variable& pv, const Class* cls) {
    TypePtr t = pv.type;
    if (t && t->kind == TypeKind::Reference) {
        if (!t->pointee) return true;  // self-ref didn't lower (CB-180)
        return t->pointee->kind == TypeKind::Struct
            && t->pointee->class_def == cls;
    }
    if (!t && pv.ast_back && !pv.ast_back->children.empty()
        && pv.ast_back->children[0]) {
        // Type didn't lower at all — AST peek: peel refs/quals down
        // to a NameRef and prefix-match the class name (instance
        // names like `vector<int>` vs the NameRef text `vector`).
        const Node* pty = pv.ast_back->children[0].get();
        while (pty && (pty->kind == NodeKind::QualifiedType
                       || pty->kind == NodeKind::ReferenceType)) {
            if (pty->children.empty()) break;
            pty = pty->children[0].get();
        }
        if (pty && pty->kind == NodeKind::NameRef && cls) {
            // #1037 — `pty->text` is the parameter type as the SOURCE
            // wrote it, so match the SPELLED class name, not the
            // qualified identity `Class::name` carries since A6.
            std::string_view cn = cls->leaf;
            return cn.size() >= pty->text.size()
                && cn.substr(0, pty->text.size()) == pty->text;
        }
    }
    return false;
}

// #1392 round 2 — [class.copy.assign]/1: a copy assignment operator is a
// non-template `operator=` with exactly one parameter of type X, X&,
// const X&, volatile X& or const volatile X& — the BY-VALUE `X` spelling
// (the copy-and-swap idiom) counts too, where a constructor's by-value
// self parameter would be ill-formed. The ASSIGNMENT classifier sites ask
// this; the constructor sites keep `ctor_param_is_selfref`.
bool assign_param_is_self(const Variable& pv, const Class* cls) {
    if (ctor_param_is_selfref(pv, cls)) return true;
    TypePtr t = pv.type;
    return t && t->kind == TypeKind::Struct && t->class_def == cls;
}

int copy_assign_param_const(const Class* f, int depth);

// D3 (#1406, #1446) — the cv-qualification of the type a REFERENCE
// source parameter of copy / move assignment operator `m` refers to,
// the datum [over.ics.rank]/3.2.6 orders and [dcl.init.ref]/5 tests for
// an rvalue (bit 1 = const, bit 2 = volatile), read off the declared
// type node because IR types carry no cv. -1 = not readable. The
// implicitly-declared move operator takes `X&&` ([class.copy.assign]/4)
// and the copy one `const X&` or `X&` as /2 decides
// (`copy_assign_param_const`).
int assign_param_referent_cv(const Function& m) {
    const Variable& pv = *m.params[1];
    if (m.implicitly_declared) {
        if (pv.type && pv.type->ref_is_rvalue) return 0;
        return copy_assign_param_const(m.owning_class, 0);
    }
    if (!pv.ast_back || pv.ast_back->children.empty()
        || !pv.ast_back->children[0]) {
        return -1;
    }
    const Node* t = pv.ast_back->children[0].get();
    return (value_category::is_cv_qualified_type(t, KeywordId::Const, {})
                ? 1 : 0)
         | (value_category::is_cv_qualified_type(t, KeywordId::Volatile, {})
                ? 2 : 0);
}

// D3 round 2 — [class.copy.assign]/2: does the copy assignment
// operator a defaulted one of class `c` would be take `const X&` (1)
// or `X&` (0)? `const X&` exactly when every direct base and every
// member of class type `M` (or array thereof) has a copy assignment
// operator whose parameter is `const M&`, `const volatile M&` or `M`,
// asked of `M`'s user-declared ones, or recursively of `M`'s own
// subobjects when it declares none. -1 = not readable. A `= default`ed
// declaration of `c` itself answers with its own parameter.
int subobject_copy_params_const(const Class* c, int depth) {
    int r = 1;
    for (const Field& fd : c->fields) {
        TypePtr ft = fd.type;
        while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
        if (!ft || ft->kind != TypeKind::Struct || !ft->class_def) continue;
        const int sc = copy_assign_param_const(ft->class_def, depth + 1);
        if (sc == 0) return 0;
        if (sc < 0) r = -1;
    }
    return r;
}

int copy_assign_param_const(const Class* f, int depth) {
    if (!f || depth > 32) return -1;
    bool declared = f->copy_assign_constrained_out;
    bool unknown = f->copy_assign_constrained_out;
    bool any_const = false;
    for (const Function* m : f->methods) {
        if (!m || m->owning_class != f || m->implicitly_declared) continue;
        if (m->is_constructor || m->is_destructor) continue;
        if (m->name != "operator=") continue;
        if (m->params.size() != 2 || !m->params[1]) continue;
        if (!assign_param_is_self(*m->params[1], f)) continue;
        if (callable_select::param_is_rvalue_ref(*m->params[1])) continue;
        declared = true;
        TypePtr pt = m->params[1]->type;
        if (pt && pt->kind == TypeKind::Struct) {
            any_const = true;
            continue;
        }
        const int cv = pt && pt->kind == TypeKind::Reference
            ? assign_param_referent_cv(*m) : -1;
        if (cv < 0) unknown = true;
        else if (cv & 1) any_const = true;
    }
    if (declared) return any_const ? 1 : unknown ? -1 : 0;
    return subobject_copy_params_const(f, depth);
}

// The parameter of `c`'s own DEFAULTED copy assignment — the one the
// synthesis builds or deletes: a `= default`ed declaration's (1 / 0,
// -1 = unreadable or two disagreeing), else the implicit one's (/2).
int defaulted_copy_assign_param_const(const Class* c) {
    int r = -2;
    for (const Function* m : c->methods) {
        if (!m || m->owning_class != c || m->implicitly_declared) continue;
        if (!m->ast_back || !m->ast_back->is_defaulted) continue;
        if (m->name != "operator=") continue;
        if (m->params.size() != 2 || !m->params[1]) continue;
        if (!assign_param_is_self(*m->params[1], c)) continue;
        if (callable_select::param_is_rvalue_ref(*m->params[1])) continue;
        TypePtr pt = m->params[1]->type;
        const int cv = pt && pt->kind == TypeKind::Reference
            ? assign_param_referent_cv(*m) : -1;
        const int mine = cv < 0 ? -1 : (cv & 1);
        r = r == -2 || r == mine ? mine : -1;
    }
    return r == -2 ? subobject_copy_params_const(c, 0) : r;
}

// [except.ctor]/3 (#764) — record that the statement just appended to
// a constructor body completes the construction of the subobject at
// flattened slot `slot`. `wrap_ctors_for_subobject_unwind` reads the
// stamps to place its cleanup-ladder boundaries; the mirror stamping
// for user-written ctors lives in `build_ctor_mem_init_prologue`.
void stamp_inits_slot(IrNode& body, std::size_t slot) {
    if (slot == SIZE_MAX) return;
    if (body.children.empty() || !body.children.back()) return;
    body.children.back()->ctor_inits_slot = static_cast<int>(slot);
}

// #1147 — a hoisted CLOSURE class. `lower_lambdas.cpp` names every one
// `__lambda_N` and `instantiate_closures.cpp` names its per-instance copies
// `__lambda_N_M`, which is exactly the prefix the AST-side predicate
// `is_closure_class_decl` (bind_capture_types.cpp) tests; `leaf` is the
// name the ClassDecl SPELLED, so it carries the prefix for both.
bool class_is_closure(const Class* c) {
    return c && c->leaf.rfind("__lambda_", 0) == 0;
}

// #2075 — the ONE "did the PROGRAM declare this special member?"
// predicate of [class.copy.assign]/2 (and of every other "user-declared"
// rule the synthesis spells). A declaration counts whether or not its
// definition has been seen — an in-class `X& operator=(const X&);`
// defined out of line later in the TU (or in another TU) is exactly as
// user-declared as an in-class definition; what does NOT count is a
// member the synthesis itself minted (`Function::implicitly_declared`),
// which a re-run of the synthesis (#1127) meets in `c->methods`.
bool is_user_declared_special(const Function* m) {
    return m && !m->implicitly_declared;
}

// #2075 — [class.copy.assign]/2: the implicitly-declared copy
// assignment operator of a class that declares a move constructor or a
// move assignment operator is defined as deleted. A class that DECLARES
// its own copy assignment has no implicit one, so the answer is false
// whatever its move members are. Asked once per class by the synthesis
// scan, from the user-declared members alone.
bool implicit_copy_assign_is_deleted(bool user_copy_assign,
                                     bool user_move_ctor,
                                     bool user_move_assign) {
    return !user_copy_assign && (user_move_ctor || user_move_assign);
}

// #2497 — [class.copy.assign]/7.1 + /7.4: a defaulted copy / move
// assignment operator of a class with a non-static data member of
// `const` non-class type is deleted, and so is one whose `const` member
// of class type `M` has no assignment operator a `const M` object can
// call (every `operator=` is a non-const member function).
// #2912 — and /7.2: one with a non-static data member of REFERENCE type
// (either form; a reference cannot be re-seated, and assigning through
// it is not what a defaulted operator does). The first such member, or
// an empty name; `is_reference` says which rule it trips. Base slots are
// never const (`Field::is_const`, which also clears `mutable` members)
// and never references.
struct AssignDeletingMember {
    std::string_view name;
    bool is_reference = false;
};
AssignDeletingMember member_deleting_assign(const Class* c) {
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        const Field& f = c->fields[i];
        if (f.type && f.type->kind == TypeKind::Reference) {
            return {f.name, true};
        }
        if (!f.is_const || f.is_mutable) continue;
        TypePtr ft = f.type;
        while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
        if (!ft) continue;
        if (ft->kind != TypeKind::Struct) return {f.name};
        const Class* m = ft->class_def;
        if (!m) continue;
        bool const_callable = false;
        for (const Function* op : m->methods) {
            if (op && op->name == "operator=" && op->is_const_method) {
                const_callable = true;
            }
        }
        if (!const_callable) return {f.name};
    }
    return {};
}

bool subtree_holds(const Node& n, const Node* target, int depth) {
    if (&n == target) return true;
    if (depth > 3) return false;
    for (const auto& c : n.children) {
        if (c && subtree_holds(*c, target, depth + 1)) return true;
    }
    return false;
}

// #2964 — [class.copy.ctor]/10.2, [class.copy.assign]/7.4: a defaulted
// copy / move member of `c` is deleted when the special member that
// overload resolution SELECTS for its subobject of class `sub` (`pick`;
// access takes no part in selecting it, [over.match.general]/3) is
// inaccessible from it. One-sided: true only when `pick` is declared in
// `sub`'s own body under `private:` — or `protected:` for a member
// subobject of a class not derived from `sub` — no friend declaration of
// `sub` may name `c`, and `c` is not nested inside `sub` ([class.access.nest]
// /1). Anything this cannot read (a template instance, an implicitly
// declared member, an unknown scope) stays accessible, the old answer —
// and so does a closure: it is hoisted out of the block that declares it,
// whose access it shares ([class.local] via [expr.prim.lambda.closure]
// /2), so its scope chain cannot answer.
bool selected_special_inaccessible(SymbolTable& st, const Class* c,
                                   const Class* sub, const Function* pick,
                                   bool is_base) {
    if (!c || !sub || !pick || !pick->ast_back || !sub->ast_back
        || !c->ast_back || pick->implicitly_declared
        || pick->owning_class != sub || class_is_closure(c)) {
        return false;
    }
    KeywordId access = KeywordId::Invalid;
    for (const auto& body : sub->ast_back->children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        KeywordId current = semantics::default_member_access(*body);
        for (const auto& m : body->children) {
            if (!m) continue;
            if (m->kind == NodeKind::AccessSpec) {
                current = m->keyword_id;
                continue;
            }
            if (subtree_holds(*m, pick->ast_back, 0)) {
                access = current;
                break;
            }
        }
    }
    if (access != KeywordId::Private
        && !(access == KeywordId::Protected && !is_base)) {
        return false;
    }
    const Scope* inner = st.scope_for(sub->ast_back);
    const Scope* from = st.scope_for(c->ast_back);
    if (!inner || !from || may_be_a_friend(*sub->ast_back, from)) return false;
    for (const Scope* s = from; s; s = s->parent) {
        if (s == inner) return false;
    }
    if (access == KeywordId::Protected) {
        std::vector<const Class*> todo(c->bases.begin(), c->bases.end());
        for (std::size_t i = 0; i < todo.size() && i < 256; ++i) {
            if (!todo[i]) continue;
            if (todo[i] == sub) return false;
            todo.insert(todo.end(), todo[i]->bases.begin(),
                        todo[i]->bases.end());
        }
    }
    return true;
}

}  // namespace

// #1050 — the assignment leg's ONE predicate (declaration comment in
// lower_internal.h). Selection is the synthesis's own
// (`best_assign_of` inside `synthesize_implicit_constructors`):
// [class.copy.assign]/1-2 self-parameter spellings, `X` by value
// included (#1392 r2), and an rvalue falls back to the copy operator
// when the class declares no move one. Asked after the synthesis, so
// every implicit operator that needs a body HAS one and every deleted
// one carries its verdict (#1337 `implicitly_deleted`, #1392
// `implicit_copy_assign_deleted`).
Lowerer::AssignRhsCategory Lowerer::assign_rhs_category(const Node& rhs_ast) {
    // `a = {1, 2}`: the source is a temporary made from the list
    // ([expr.assign]/8).
    if (rhs_ast.kind == NodeKind::InitList) return AssignRhsCategory::Rvalue;
    return rhs_category_with_cv(!value_category::is_lvalue_expr_shape(rhs_ast),
                                rhs_ast);
}

Lowerer::AssignRhsCategory Lowerer::rhs_category_with_cv(bool is_rvalue,
                                                         const Node& rhs_ast) {
    if (!is_rvalue) return AssignRhsCategory::Lvalue;
    if (value_category::is_const_qualified_expr_shape(
            rhs_ast, [this](const Node& tid) -> NodePtr {
                return try_reduce_alias_template_id(tid, st_);
            })) {
        return AssignRhsCategory::ConstRvalue;
    }
    return AssignRhsCategory::Rvalue;
}

Lowerer::AssignVerdict Lowerer::class_assign_op(Class* cls,
                                                AssignRhsCategory rhs,
                                                Function** op_out) {
    if (op_out) *op_out = nullptr;
    if (!cls) return AssignVerdict::Trivial;
    Function* copy_op = nullptr;
    Function* move_op = nullptr;
    for (Function* m : cls->methods) {
        if (!m || m->owning_class != cls) continue;
        if (m->is_constructor || m->is_destructor) continue;
        if (m->name != "operator=") continue;
        if (m->params.size() != 2 || !m->params[1]) continue;
        if (!assign_param_is_self(*m->params[1], cls)) continue;
        if (callable_select::param_is_rvalue_ref(*m->params[1])) {
            if (!move_op) move_op = m;
        } else {
            if (!copy_op) copy_op = m;
        }
    }
    // #1050 r2 — only a NON-const rvalue can bind `X&&`; a const one
    // falls to the copy operator exactly as an lvalue does
    // ([dcl.init.ref]/5, see `AssignRhsCategory`).
    Function* op = (rhs == AssignRhsCategory::Rvalue && move_op) ? move_op
                                                                 : copy_op;
    if (!op) {
        // #2906 — the operator this category selects is a user-declared
        // one whose constraints are not satisfied: no viable operator
        // ([over.match.viable]/3), and no implicit one either
        // ([class.copy.assign]/2). An rvalue falls to the copy operator
        // only when no move operator is declared at all.
        const bool selects_move = rhs == AssignRhsCategory::Rvalue
            && cls->move_assign_constrained_out;
        if (selects_move || cls->copy_assign_constrained_out) {
            return AssignVerdict::Deleted;
        }
        // No Function at all: either the implicit operator is trivial
        // (the synthesis discarded its call-free body), or it is the
        // copy assignment a user-declared move member deletes, which
        // #1392 records on the CLASS because no Function exists for it.
        // An rvalue with no move operator falls back to that same copy
        // operator, so the class flag answers both categories.
        return cls->implicit_copy_assign_deleted ? AssignVerdict::Deleted
                                                 : AssignVerdict::Trivial;
    }
    if (op_out) *op_out = op;
    if (op->implicitly_deleted || (op->ast_back && op->ast_back->is_deleted)) {
        return AssignVerdict::Deleted;
    }
    return AssignVerdict::Call;
}

void Lowerer::own_assign_trivial(IrNode& assign, Class* cls,
                                 AssignRhsCategory rhs) {
    if (assign.kind != IrKind::Assign || !cls) return;
    if (class_assign_op(cls, rhs) != AssignVerdict::Trivial) return;
    // 2 = the move operator's selection, 1 = the copy operator's (an
    // lvalue or a const rvalue) — the census re-asks with the same one.
    assign.trivial_bitwise = rhs == AssignRhsCategory::Rvalue ? 2 : 1;
}

// [namespace.udecl]/3 — the direct base whose constructors the member
// using-declaration `ud` (`using A::A;`, `using A<int>::A;`) inherits
// into `c`, or null when `ud` names no constructor / no unique base.
// ONE reader for both the concrete forwarder synthesis
// (`synthesize_implicit_constructors`) and the ctor-TEMPLATE leg
// (`try_instantiate_ctor_template`, #1873).
Class* Lowerer::inherited_ctor_base(Class* c, const Node& ud) {
    const Node* ch = &ud;
    if (!c || ch->kind != NodeKind::UsingDecl) return nullptr;
    if (ch->keyword_id == KeywordId::Enum) return nullptr;
    if (ch->children.empty() || !ch->children[0]) return nullptr;
    const Node& tgt = *ch->children[0];
    if (tgt.kind != NodeKind::QualifiedName) return nullptr;
    if (tgt.children.size() < 2) return nullptr;
    const Node* qual = tgt.children[tgt.children.size() - 2].get();
    const Node* nm   = tgt.children[tgt.children.size() - 1].get();
    if (!qual || !nm) return nullptr;
    if (nm->kind != NodeKind::NameRef) return nullptr;
    // `using A<int>::A;` — a class-template base spells its
    // qualifier as a TemplateId. The template-name child is
    // what the ctor name has to match.
    const Node* qual_name = qual;
    if (qual->kind == NodeKind::TemplateId) {
        if (qual->children.empty() || !qual->children[0]) return nullptr;
        qual_name = qual->children[0].get();
        // #2952 — `using n::TB<int>::TB;`: the template-name of a
        // namespace-qualified template-id is the head's LAST component.
        if (qual_name->kind == NodeKind::QualifiedName) {
            if (qual_name->children.empty() || !qual_name->children.back())
                return nullptr;
            qual_name = qual_name->children.back().get();
        }
    }
    // `using A::A;` — the last two components spell the same
    // name. `using A::f;` (an ordinary member) never does. Two forms
    // ([class.qual]/2) spell two names, and then the qualifier is
    // resolved as a type below:
    //   - /2.2 in an instance (#3332), a base that is a template
    //     parameter: the parser's mark says so;
    //   - /2.1, the injected-class-name of the class an alias names:
    //     `using std::string::basic_string;`.
    const bool renamed = qual_name->kind != NodeKind::NameRef
                         || qual_name->text != nm->text;
    const bool marked = ast_helpers::using_names_constructors(ud);
    // A base's `Class` name is either the plain class name or
    // an instance spelling `Name<args>`; both name the ctor
    // `Name`.
    auto base_named = [](std::string_view bn,
                         std::string_view want) {
        if (bn == want) return true;
        return bn.size() > want.size()
               && bn.compare(0, want.size(), want) == 0
               && bn[want.size()] == '<';
    };
    // The injected-class-name of `b`: an instance's leaf keeps its
    // namespace (`n::TB<int>`).
    auto injected_name = [](const Class& b) {
        std::string_view n = b.leaf;
        n = n.substr(0, n.find('<'));
        const std::size_t colons = n.rfind("::");
        return colons == std::string_view::npos ? n : n.substr(colons + 2);
    };
    if (renamed && !marked
        && std::none_of(c->bases.begin(), c->bases.end(), [&](const Class* b) {
               return b && injected_name(*b) == nm->text;
           }))
        return nullptr;
    // #559 — an instantiated base `Class` carries its arguments
    // in its name (`A<char>`), so spell the qualifier the same
    // way and match exactly. Matching on the head component
    // alone would attribute `using A<char>::A;` to whichever
    // `A<…>` base comes first, inheriting the wrong
    // specialization's constructors and leaving the named base
    // subobject default-initialized. Same hazard, same cure as
    // the mem-init matcher (#547, lower_bodies.cpp).
    std::string qual_canon;
    Class* base = nullptr;
    if (!renamed && qual->kind == NodeKind::TemplateId
        && canonicalize_template_id(*qual, qual_canon)) {
        for (Class* b : c->bases) {
            if (b && b->name == qual_canon) { base = b; break; }
        }
    }
    if (!base && !renamed) {
        // No exact spelling to match on: a plain NameRef
        // qualifier (a non-template base, or the injected
        // class name inside the template), or a TemplateId
        // whose arguments don't spell the same as the
        // instance's (an alias argument, an unfolded NTTP).
        // Fall back to the bare template name, but only when
        // it picks out exactly one base — so two
        // specializations of one template can never swap.
        for (Class* b : c->bases) {
            // #1037 — `nm->text` is the name as written in
            // `using Base::Base;`.
            if (!b || (!base_named(b->leaf, nm->text) && injected_name(*b) != nm->text))
                continue;
            if (base) return nullptr;  // two candidates → none
            base = b;
        }
    }
    if (!base && (renamed || qual->kind == NodeKind::NameRef)) {
        // #2952 — the qualifier names the base through an ALIAS (`using
        // AB::AB;` with `using AB = B;`, `using AT::AT;` with `using AT =
        // n::TB<long>;`): no spelling above can match, but the qualifier
        // still denotes the base class ([class.qual]/2.2 — the last
        // component names the constructors of the class it denotes).
        // Resolve it as a TYPE and compare classes. Asked only after
        // every spelling route failed, so the forms those already
        // answer keep their answers. A longer path (`using m::MB::MB;`)
        // is resolved WHOLE: its components carry no binding of their
        // own, so the qualifier alone would be looked up unqualified.
        TypePtr qt = nullptr;
        if (tgt.children.size() > 2) {
            Node prefix;
            prefix.kind = NodeKind::QualifiedName;
            prefix.start_loc = tgt.start_loc;
            prefix.end_loc = tgt.end_loc;
            for (std::size_t i = 0; i + 1 < tgt.children.size(); ++i) {
                if (!tgt.children[i]) return nullptr;
                prefix.children.push_back(deep_copy(*tgt.children[i]));
            }
            qt = lower_type(prefix);
        } else {
            qt = lower_type(*qual);
        }
        if (qt && qt->kind == TypeKind::Struct && qt->class_def) {
            for (Class* b : c->bases) {
                if (b == qt->class_def
                    && (!renamed || marked || injected_name(*b) == nm->text)) {
                    base = b;
                    break;
                }
            }
        } else if (renamed && !marked) {
            // An alias in `c` itself (`using Base = BS; using Base::BS;`): the scope of `c`
            // holds the constructors under the name `BS`, so its target is not found as a
            // type there. The one base whose injected-class-name is meant.
            for (Class* b : c->bases) {
                if (!b || injected_name(*b) == qual_name->text) return nullptr;
                if (injected_name(*b) != nm->text) continue;
                if (base) return nullptr;
                base = b;
            }
        }
    }
    return base;
}

// #2300 T7d-2a — a DYNAMIC class ([class.virtual]/1 a polymorphic
// class, or one with a virtual base): one that has, or inherits, a
// virtual member function, or has a virtual base anywhere. Asked before
// `build_vtables` runs, so it reads the declarations: an overrider not
// spelled `virtual` is caught through the base that declares it.
bool class_declares_dynamic(const Class* c, int depth) {
    if (!c || depth > 64) return false;
    for (std::size_t k = 0; k < c->base_is_virtual.size(); ++k)
        if (c->base_is_virtual[k]) return true;
    if (!c->virtual_subobjects.empty()) return true;
    for (const Function* m : c->methods)
        if (m && m->owning_class == c && m->is_virtual) return true;
    for (const Class* b : c->bases)
        if (class_declares_dynamic(b, depth + 1)) return true;
    return false;
}

// #2300 T7d-2a review r1 — a class whose object REPRESENTATION holds a
// vptr: a dynamic class, or one with a member (or an array of members)
// that holds one. Its image carries those vptrs, so it is copied and
// moved memberwise too (each subobject by its own constructor), never by
// a whole-object image a subobject's constructor then overwrites.
bool class_holds_vptr(const Class* c, int depth) {
    if (!c || depth > 64) return false;
    if (class_declares_dynamic(c, 0)) return true;
    if (c->ast_back && c->ast_back->keyword_id == KeywordId::Union) return false;
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        if (i < c->field_origin.size() && c->field_origin[i] != c) continue;
        TypePtr ft = c->fields[i].type;
        while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
        if (ft && ft->kind == TypeKind::Struct && ft->class_def
            && ft->class_def != c && class_holds_vptr(ft->class_def, depth + 1))
            return true;
    }
    for (const Class* b : c->bases)
        if (class_holds_vptr(b, depth + 1)) return true;
    return false;
}

namespace {
// One viable subobject `operator=` for `best_assign_of` in
// `synthesize_implicit_constructors` (#1406 #1446). At namespace scope,
// not local to that lambda: cpplet compiling itself leaves the members
// of a class local to a lambda untyped inside `std::vector<Cand>`'s
// instance (`reverse_iterator<const Cand*>`, CPPLET_UNTYPED_STRICT) —
// the d16 gate-e lower/execute rungs and the untyped ratchet. That gap
// is #3189; keep the class here until it closes.
struct AssignCand {
    Function* fn;
    bool by_value;
    int rank;      // 2 = `F&&` for the xvalue, 1 = an lvalue ref
    int src_cv;
    int obj_cv;
};
}  // namespace

IrNodePtr Lowerer::complete_ctor_call_in(Function* fn, IrNodePtr stmt,
                                         const Node& src) {
    Function* const saved_fn = current_fn_;
    Class* const saved_cls = current_class_;
    Scope* const saved_scope = current_scope_;
    // The names in a default argument are the called constructor's class's
    // ([dcl.fct.default]/5).
    current_fn_ = fn;
    current_class_ = stmt->children[0]->callee->owning_class;
    current_scope_ = current_class_ && current_class_->ast_back
                         ? st_.scope_for(current_class_->ast_back) : nullptr;
    if (!current_scope_) current_scope_ = &st_.root();
    const int slot = stmt->ctor_inits_slot;
    IrNodePtr whole = with_ctor_default_args(std::move(stmt), src);
    whole->ctor_inits_slot = slot;
    current_fn_ = saved_fn;
    current_class_ = saved_cls;
    current_scope_ = saved_scope;
    return whole;
}

// The implicit constructors are built before the globals, the destructors
// and the by-address classes are known, so a default argument their calls
// need (`struct N { N(int a = ++c); }; struct H { N n; };`) cannot be lowered
// there: it is a placeholder where it names a global, and its temporaries
// were never destroyed. The calls are completed here, before the first body
// is lowered.
void Lowerer::complete_synthesized_ctor_calls() {
    synth_default_args_ready_ = true;
    const std::size_t n = module_->functions.size();
    for (std::size_t i = 0; i < n; ++i) {
        Function* fn = module_->functions[i].get();
        if (!fn || !fn->is_constructor || !fn->body) continue;
        const auto walk = [&](auto& self, IrNode& parent) -> void {
            for (IrNodePtr& c : parent.children) {
                if (!c) continue;
                const IrNode* call = c->kind == IrKind::ExprStmt && !c->children.empty()
                                         ? c->children[0].get() : nullptr;
                if (call && call->kind == IrKind::Call && call->callee
                    && call->callee->is_constructor && call->ast_back)
                    c = complete_ctor_call_in(fn, std::move(c), *call->ast_back);
                else
                    self(self, *c);
            }
        };
        walk(walk, *fn->body);
    }
}

namespace {
// Does the default member initializer of a member of type `t` call a constructor
// (a class that is no aggregate), or may it bind a temporary that lives until the
// constructor of the object exits ([class.temporary]/6 with [class.base.init]/11:
// an aggregate with a reference or a list in it)?
bool initializer_needs_a_constructor(TypePtr t) {
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    return t && t->kind == TypeKind::Struct && t->class_def
        && (!t->class_def->is_aggregate() || type_may_hold_binding(t));
}

// Does it matter when the initializer runs: does it call, store, throw, or read
// what a constructor may have written — a member (#1318), a variable? Such a one
// belongs to a constructor, at its place in the order ([class.base.init]/13), never
// to the storage build; and one that a clause of a mem-initializer replaces must
// not run at all ([dcl.init.aggr]/5). `constant`: a variable that never changes.
template <class Constant>
bool initializer_has_a_place(const Node& n, const Constant& constant) {
    switch (n.kind) {
        case NodeKind::CallExpr: case NodeKind::NewExpr: case NodeKind::DeleteExpr:
        case NodeKind::ThrowExpr: case NodeKind::PostfixUnaryOp: case NodeKind::ThisExpr:
            return true;
        case NodeKind::UnaryOp:
            if (n.punct_id == PunctuatorId::PlusPlus || n.punct_id == PunctuatorId::MinusMinus) return true;
            break;
        case NodeKind::LambdaExpr:
            return false;
        case NodeKind::NameRef: case NodeKind::QualifiedName:
            if (const Declaration* d = n.resolved_decl)
                return d->kind == DeclKind::Variable && !constant(*d);
            break;
        default:
            break;
    }
    for (const auto& c : n.children)
        if (c && initializer_has_a_place(*c, constant)) return true;
    return false;
}
}  // namespace

void Lowerer::synthesize_implicit_constructors() {
    std::unordered_set<Class*> done;
    std::unordered_set<Class*> visiting;

    // pick + effectiveness in one step. The probe type drives the
    // copy-vs-move preference through the regular scorer: a plain
    // `Struct` arg prefers the copy ctor (100 vs 80), a
    // `Reference(Struct)` arg prefers the move ctor (110 vs 90)
    // with automatic fallback to copy when no move ctor exists.
    // "Will be callable at runtime" is [P6] RequireRuntimeBody —
    // a POST-pick filter unique to this pass (callable_select.h).
    auto pick_effective = [&](Class* c, TypePtr probe, RefConst source) -> Function* {
        std::vector<TypePtr> args;
        if (probe) args.push_back(probe);
        Function* f = pick_constructor(c, args);
        // #1400 — the implicit member copies from a `const` object.
        if (probe && c->ast_back) {
            if (Function* k = copy_ctor_by_source_constness(c, f, [&] { return source; }))
                f = k;
        }
        return callable_select::ctor_has_runtime_body(f) ? f : nullptr;
    };
    // #2497 — the same pick for the copy / move of a member declared
    // `const` (not `mutable`): [class.copy.ctor]/14 initialises it from
    // `static_cast<const C&&>(x.m)` (move) or the const lvalue `x.m`
    // (copy), which only a reference to `const C` binds — the implicit
    // MOVE of a `const C` member runs `C(const C&)`, never `C(C&&)`.
    auto pick_effective_const_src = [&](Class* c, TypePtr probe) -> Function* {
        std::vector<TypePtr> args;
        if (probe) args.push_back(probe);
        const callable_select::ConstSourceVeto veto;
        Function* f = callable_select::pick_constructor_by_types(
            module_->target.info, c, args, /*allow_udc=*/false,
            /*allow_explicit=*/true, /*arg_is_null=*/nullptr,
            /*arg_brace_elems=*/nullptr, /*arg_is_const=*/nullptr, &veto);
        return callable_select::ctor_has_runtime_body(f) ? f : nullptr;
    };

    // The constructor for a subobject: a move (`kind` 2) may call a template (#2963).
    // `source`: of a copy, the constness of the subobject that is copied.
    auto pick_for_body = [&](Class* c, TypePtr probe, int kind, bool const_src,
                             RefConst source = RefConst::Const) -> Function* {
        if (kind == 2)
            if (const MovedByTemplate* t = moved_by_template(c, /*assign=*/false, const_src)) return t->function;
        return const_src ? pick_effective_const_src(c, probe) : pick_effective(c, probe, source);
    };

    // `&obj->slot`. The `this` param (Pointer) needs an explicit
    // Deref; a Reference-typed source param must NOT get one — the
    // interpreter's VarRef evaluator auto-derefs Reference-typed
    // vars (cps_interp.cpp KVarRef place/rvalue cases), so an
    // explicit Deref on top would deref the referent's own payload.
    auto slot_lvalue = [&](Variable* obj, Class* cls, std::size_t idx,
                            TypePtr slot_t, const Node& src) -> IrNodePtr {
        IrNodePtr base;
        auto ref = make_node(IrKind::VarRef, src);
        ref->var_ref = obj;
        ref->type = obj->type;
        if (obj->type && obj->type->kind == TypeKind::Pointer) {
            auto deref = make_node(IrKind::UnaryOp, src);
            deref->un_op = UnOp::Deref;
            deref->type = module_->types.struct_of(cls);
            deref->children.push_back(std::move(ref));
            base = std::move(deref);
        } else {
            base = std::move(ref);  // Reference param — auto-derefed
        }
        auto fa = make_node(IrKind::FieldAccess, src);
        fa->class_ref = cls;
        fa->field_index = static_cast<std::uint32_t>(idx);
        fa->type = slot_t;
        fa->children.push_back(std::move(base));
        return fa;
    };
    auto slot_addr = [&](Variable* obj, Class* cls, std::size_t idx,
                          TypePtr slot_t, const Node& src) -> IrNodePtr {
        auto addr = make_node(IrKind::UnaryOp, src);
        addr->un_op = UnOp::AddrOf;
        addr->type = module_->types.pointer_to(slot_t);
        addr->children.push_back(
            slot_lvalue(obj, cls, idx, slot_t, src));
        return addr;
    };

    // The memberwise copy / assignment of a union copies its object
    // representation ([class.copy.ctor]/15, [class.copy.assign]/13): which
    // member is active is not known, and reading an inactive one is wrong.
    // Appends one store for the union `slot` belongs to, at the union's
    // first slot; true when `slot` is such a member and is dealt with.
    auto copy_union_slot = [&](IrNode& out, Variable* to, Variable* from, Class* cls,
                               std::size_t slot, bool move) -> bool {
        if (slot >= cls->field_union_rep.size() || cls->field_union_rep[slot] < 0) return false;
        const int rep = cls->field_union_rep[slot];
        std::int64_t begin = -1, end = 0;
        std::size_t first = SIZE_MAX, at = SIZE_MAX;
        for (std::size_t i = 0; i < cls->field_union_rep.size(); ++i) {
            if (cls->field_union_rep[i] != rep) continue;
            if (first == SIZE_MAX) first = i;
            if (cls->fields[i].bit_width >= 0) return false;   // no address to copy from
            const std::int64_t off = field_byte_offset(module_->target, cls, i);
            if (begin < 0 || off < begin) { begin = off; at = i; }
            end = std::max(end, off + type_byte_size(module_->target, cls->fields[i].type));
        }
        if (begin < 0 || end <= begin) return false;
        if (slot != first) return true;
        TypePtr bytes = module_->types.array_of(
            module_->types.int_t(::target::IntKind::UChar), static_cast<std::uint32_t>(end - begin));
        auto image = [&](Variable* obj) {
            auto cv = make_node(IrKind::Convert, *cls->ast_back);
            cv->type = module_->types.pointer_to(bytes);
            cv->children.push_back(slot_addr(obj, cls, at, cls->fields[at].type, *cls->ast_back));
            auto lv = make_node(IrKind::UnaryOp, *cls->ast_back);
            lv->un_op = UnOp::Deref;
            lv->type = bytes;
            lv->children.push_back(std::move(cv));
            return lv;
        };
        auto asg = make_node(IrKind::Assign, *cls->ast_back);
        asg->type = bytes;
        asg->trivial_bitwise = move ? 2 : 1;
        asg->children.push_back(image(to));
        auto rd = make_node(IrKind::LValueToRValue, *cls->ast_back);
        rd->type = bytes;
        rd->children.push_back(image(from));
        asg->children.push_back(std::move(rd));
        auto st = make_node(IrKind::ExprStmt, *cls->ast_back);
        st->children.push_back(std::move(asg));
        out.children.push_back(std::move(st));
        return true;
    };

    auto call_stmt = [&](Function* ctor, IrNodePtr this_addr,
                          IrNodePtr src_addr, bool subobject,
                          const Node& src, Function* owner_fn) -> IrNodePtr {
        auto call = make_node(IrKind::Call, src);
        call->callee = ctor;
        call->type = module_->types.void_t();
        call->ctor_subobject_call = subobject;
        call->children.push_back(std::move(this_addr));
        if (src_addr) call->children.push_back(std::move(src_addr));
        auto stmt = make_node(IrKind::ExprStmt, src);
        stmt->children.push_back(std::move(call));
        // #2300 T7d-2a — a subobject's default constructor whose
        // parameters all have default arguments (`S(int u = 7)`) gets
        // them, as every other constructor call does — once the phase that
        // lowers expressions has begun (`complete_synthesized_ctor_calls`).
        return synth_default_args_ready_
            ? complete_ctor_call_in(owner_fn, std::move(stmt), src)
            : std::move(stmt);
    };

    auto base_slot_of = [&](Class* cls, Class* base) -> std::size_t {
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i < cls->field_origin.size()
                && cls->field_origin[i] == base) {
                return i;
            }
        }
        return SIZE_MAX;
    };

    // Fields reference other classes, so member classes are ensured
    // first — a member whose own copy ctor is itself synthesized is
    // then found by `pick_effective` exactly like a user one
    // (same trivial transitivity as the dtor-synthesis pair).
    std::function<void(Class*)> ensure = [&](Class* c) {
        if (!c || done.count(c) || visiting.count(c)) return;
        visiting.insert(c);
        for (const auto& f : c->fields) {
            // #1012 — peel array extents: `N a[2]` depends on `N`'s
            // implicit ctors exactly as a plain `N a` does, and
            // `array_field_lowerable` asks about them from inside
            // this pass. Without the peel the element class was still
            // unsynthesized when the enclosing class was built, so the
            // predicate answered differently here and in the stamp.
            TypePtr ft = f.type;
            while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
            if (ft && ft->kind == TypeKind::Struct && ft->class_def) {
                ensure(ft->class_def);
            }
        }
        for (Class* b : c->bases) ensure(b);
        for (Class* vb : c->virtual_subobjects) ensure(vb);
        visiting.erase(c);
        done.insert(c);

        const Node* anchor = c->ast_back;
        if (!anchor) return;                 // no source node to hang bodies on
        // The copies of a union are those of its bytes ([class.copy.ctor]/15), or deleted.
        const bool of_union = anchor->keyword_id == KeywordId::Union;

        // [expr.prim.lambda.closure]/13 (#1147) — a closure type with
        // captures has NO default constructor and a DELETED copy
        // assignment operator (so no implicit move assignment either);
        // it keeps the implicitly-declared copy and move CONSTRUCTORS
        // and the destructor. A CAPTURELESS closure is
        // default-constructible and copy-assignable since C++20, so it
        // takes every arm below unchanged. Every closure — the primary
        // `__lambda_N` and the per-instance `__lambda_N_M` alike — is
        // reached by this one pass, so both get the same set.
        // #2904 — "with captures" is the lambda's SYNTAX, a lambda-capture
        // ([=] / [&] capturing nothing included), not its field count.
        const bool capturing_closure = class_is_closure(c)
            && closure_has_lambda_capture(*c->ast_back, !c->fields.empty());
        // #2300 T7d-2a — every implicit special member of a DYNAMIC class
        // is a real Function, trivial or not: each construction of such
        // an object is then a constructor call (the one place T7d-2b's
        // `InitVPtrs` writes its vptrs), and each assignment a call that
        // never touches them (docs/design/interp-byte-heap.md §3 T7d-2a).
        const bool dynamic = class_declares_dynamic(c, 0);
        const bool holds_vptr = class_holds_vptr(c, 0);
        // Give a member the same representation a user `= delete` has —
        // a body-less declaration node stamped `is_deleted` — instead of
        // simply not declaring it. That is what makes a USE loud:
        // `report_deleted_ctor_pick` (the declared-object route) and the
        // deleted member-call arm in `lower_call` both key on exactly
        // this, `ctor_has_runtime_body` refuses to call one, and
        // `find_own_assign` stops handing an enclosing class's
        // memberwise assignment a closure `operator=` to call.
        auto delete_special = [&](Function* fn, NodeKind decl_kind,
                                   const char* why) {
            auto nd = std::make_unique<Node>();
            nd->kind = decl_kind;
            nd->start_loc = c->start_loc;
            nd->end_loc = c->start_loc;
            nd->is_deleted = true;
            nd->deleted_reason = st_.intern(why);
            fn->ast_back = &own_synth_node(std::move(nd));
        };

        // A template assignment competes with the implicit copy/move
        // members. Keep their trivial bodies so overload selection can
        // name them instead of treating a bitwise fallback as absent.
        bool has_assignment_template = false;
        if (anchor) for (const auto& body : anchor->children) {
            if (!body || body->kind != NodeKind::ClassBody) continue;
            for (const auto& member : body->children) {
                if (!member || member->kind != NodeKind::TemplateDecl) continue;
                const Node* fn = template_wrapped_decl(*member);
                if (fn && (fn->kind == NodeKind::FuncDef || fn->kind == NodeKind::FuncDecl)
                    && fn->children.size() > 1 && fn->children[1]
                    && fn->children[1]->kind == NodeKind::OperatorName
                    && fn->children[1]->punct_id == PunctuatorId::Assign)
                    has_assignment_template = true;
            }
        }

        // ---- scan own special members ------------------------------
        bool has_any_ctor = false, has_default = false, has_copy = false, has_move = false;
        bool has_own_dtor = false;
        bool has_copy_assign = false, has_move_assign = false;
        // #2075 — the same three questions asked of the USER-declared
        // members only (`is_user_declared_special`). The `has_*` flags
        // above also see what an earlier run of this synthesis minted
        // — that is what keeps a re-run idempotent — so they cannot
        // answer [class.copy.assign]/2, which is about declarations.
        bool user_copy_assign = false, user_move_assign = false;
        bool user_move_ctor = false;
        Function* fill_default = nullptr;    // `= default` decls with no
        Function* fill_copy = nullptr;       // body yet — candidates for
        Function* fill_move = nullptr;       // memberwise body fill.
        Function* fill_copy_assign = nullptr;
        Function* fill_move_assign = nullptr;
        for (Function* m : c->methods) {
            if (!m || m->owning_class != c) continue;
            if (m->is_destructor) { has_own_dtor = true; continue; }
            if (!m->is_constructor) {
                // #470 — copy/move assignment operators live in the
                // same synthesis pass. Only self-class-ref
                // single-param `operator=` counts (converting
                // assigns like `operator=(int)` don't suppress the
                // implicit one).
                if (m->name == "operator="
                    && m->params.size() == 2 && m->params[1]
                    && assign_param_is_self(*m->params[1], c)) {   // #1392 r2
                    // #1053 — either spelling of `= default`.
                    const bool defaulted_no_body_assign =
                        callable_select::is_explicitly_defaulted(m)
                        && !m->body;
                    const bool user = is_user_declared_special(m);
                    if (callable_select::param_is_rvalue_ref(*m->params[1])) {
                        has_move_assign = true;
                        if (user) user_move_assign = true;
                        if (defaulted_no_body_assign) {
                            fill_move_assign = m;
                        }
                    } else {
                        has_copy_assign = true;
                        if (user) user_copy_assign = true;
                        if (defaulted_no_body_assign) {
                            fill_copy_assign = m;
                        }
                    }
                }
                continue;
            }
            has_any_ctor = true;
            const std::size_t user_params =
                m->params.size() >= 1 ? m->params.size() - 1 : 0;
            const bool defaulted_no_body =
                callable_select::is_explicitly_defaulted(m) && !m->body;
            if (user_params == 0) {
                has_default = true;
                if (defaulted_no_body) fill_default = m;
                continue;
            }
            if (ctor_may_copy_or_move(*m, c)) {
                if (callable_select::param_is_rvalue_ref(*m->params[1])) {
                    has_move = true;
                    if (is_user_declared_special(m)) user_move_ctor = true;
                    if (defaulted_no_body) fill_move = m;
                } else {
                    has_copy = true;
                    if (defaulted_no_body) fill_copy = m;
                }
            }
        }

        // #2906 — a constrained-out copy / move assignment operator has
        // no Function, but it is user-declared all the same.
        if (c->copy_assign_constrained_out) {
            has_copy_assign = true;
            user_copy_assign = true;
        }
        if (c->move_assign_constrained_out) {
            has_move_assign = true;
            user_move_assign = true;
        }

        // ---- [class.copy.assign]/2 (#1392) -------------------------
        // A user-declared MOVE constructor or move assignment operator
        // deletes the implicitly-declared copy assignment operator.
        // The arm below is gated on exactly that, so it builds no
        // Function — the deletion has to be recorded on the CLASS or
        // an enclosing class can never see it (`deleting_subobject`
        // asks `best_assign_of`, which can only answer with a
        // Function). Stamped here, after the declared-member scan and
        // before this class is used as anybody's subobject.
        //
        // #2075 — from the USER-declared members only. Asked with the
        // `has_*` flags, a re-run of this pass for a late-seen class
        // (#1127, `lower_class_init.cpp`) re-stamped every earlier
        // class: the implicit move ctor the first run minted read as a
        // "user-declared move constructor", and a class whose copy
        // assignment was trivial (no Function kept) became DELETED —
        // `std::variant<…, Box>`'s `storage` rejected `a = b` at
        // std/variant:216 the moment any variant member template was
        // instantiated during body lowering.
        c->implicit_copy_assign_deleted = implicit_copy_assign_is_deleted(
            user_copy_assign, user_move_ctor, user_move_assign)
            || (!user_copy_assign && !member_deleting_assign(c).name.empty());

        // ---- [class.copy.ctor]/10, [class.copy.assign]/7 (#1337) ---
        // An implicitly-declared — or explicitly `= default`ed
        // ([dcl.fct.def.default]/5) — special member is DEFINED AS
        // DELETED when the corresponding special member of a base or
        // non-static data member subobject is deleted. Until now the
        // synthesis only ever asked "does this subobject need a real
        // call?", and a DELETED member answered exactly like a trivial
        // one (no call needed): the whole function was then discarded
        // and the class fell back to the built-in bitwise semantics.
        // `struct Q { std::unique_ptr<int> u; }; Q a, b; b = a;` ran
        // silently with two owners on one cell where clang rejects the
        // program. Deleted is not absent.
        //
        // ONE walk, four questions, and the verdict is recorded ON the
        // Function (`implicitly_deleted`, see ir.h) — the same datum a
        // user `= delete` puts on its AST node — so every consumer of
        // `callable_select::is_deleted_function` refuses a USE of it
        // exactly as it refuses the user-written spelling.
        //
        // One-sided by construction: only a subobject whose BEST MATCH
        // exists AND is deleted counts. A subobject with no matching
        // special member at all is the ordinary trivial case (cpplet
        // synthesizes nothing for it), never a deletion. Transitive for
        // free — a member class whose own implicit copy this pass just
        // marked deleted is picked here as a deleted candidate, because
        // `ensure` visits members before their owner.
        enum : int { kCopyCtor = 1, kMoveCtor = 2,
                     kCopyAssign = 3, kMoveAssign = 4 };
        // The candidate `find_own_assign` (below) would find, WITHOUT
        // its callable filter — the deleted operator is exactly what
        // that filter drops and exactly what this question is about.
        //
        // D3 (#1406, #1446) — that candidate is the one overload
        // resolution SELECTS for the source the defaulted operator hands
        // the subobject ([class.copy.assign]/7.4, /12): an xvalue `F`
        // for the move kind, an `F` lvalue for the copy kind (`const`
        // when the holder's operator takes `const X&`, /2). Viable: the
        // by-value
        // `F` always (an identity conversion, [over.best.ics]/6); an
        // rvalue reference for the xvalue; a reference to `const` (not
        // `volatile`, [dcl.init.ref]/5) for the xvalue, to `const` or
        // `const volatile` for the const lvalue, any lvalue reference
        // for the non-const one. Best: an rvalue
        // reference over an lvalue one for the xvalue (/3.2.3), then the
        // less cv-qualified referent (/3.2.6) — orderings that hold only
        // between two REFERENCE bindings, so the by-value `F` beside any
        // viable reference is AMBIGUOUS (`operator=(F)` + `operator=(
        // const F&)`, `operator=(F)` + `operator=(F&&)` for an rvalue),
        // which deletes the defaulted operator exactly as a deleted pick
        // does; `*ambiguous` says so. Before this the first-declared
        // operator of each reference form answered: the pair above was
        // never deleted, `operator=(F&) = delete;` declared before
        // `operator=(const F&)` deleted the enclosing class's copy, and
        // `operator=(F&)` declared before `operator=(F)` was CALLED with
        // a const source. One-sided: a parameter whose cv cannot be read,
        // or no candidate viable for the modelled source, keeps the
        // first-declared answer; `operator=` templates are not
        // candidates here (#2905).
        //
        // D3 round 2 — overload resolution has TWO arguments here: the
        // subobject is the implicit object argument, a non-const,
        // non-volatile LVALUE, so an `&&`-qualified operator is not
        // viable ([over.match.funcs]/5) and a less cv-qualified object
        // binding is the better one ([over.ics.rank]/3.2.6:
        // `operator=(const F&)` over its `const` / `volatile` overloads,
        // `std::atomic`'s plain and `volatile` pair); the copy kind's
        // source is const exactly when the holder's own copy assignment
        // takes `const X&` (`defaulted_copy_assign_param_const`, /2: a
        // sibling with only `operator=(M&)` makes it `X&`, and then
        // `operator=(F&)` beats `operator=(const F&)`). Best = the
        // candidate not worse than every other in both arguments and
        // better in one ([over.match.best]/2.1); none = ambiguous. A
        // candidate with a requires-clause (subsumption may break the
        // tie, /2.6), or a holder parameter this cannot read, keeps the
        // first-declared answer.
        const int holder_copy_src = defaulted_copy_assign_param_const(c);
        auto best_assign_of = [&](Class* f, bool want_move,
                                  bool* ambiguous = nullptr) -> Function* {
            if (ambiguous) *ambiguous = false;
            using Cand = AssignCand;
            std::vector<Cand> viable;
            Function* copy_op = nullptr;
            Function* move_op = nullptr;
            bool known = want_move || holder_copy_src >= 0;
            for (Function* m : f->methods) {
                if (!m || m->owning_class != f) continue;
                if (m->is_constructor || m->is_destructor) continue;
                if (m->name != "operator=") continue;
                if (m->params.size() != 2 || !m->params[1]) continue;
                if (!assign_param_is_self(*m->params[1], f)) continue;   // #1392 r2
                const bool rref =
                    callable_select::param_is_rvalue_ref(*m->params[1]);
                if (rref) {
                    if (!move_op) move_op = m;
                } else {
                    if (!copy_op) copy_op = m;
                }
                if (!known) continue;
                if (m->ref_qualifier == Function::RefQualifier::Rvalue) {
                    continue;
                }
                if (m->ast_back && has_requires_clause(*m->ast_back)) {
                    known = false;
                    continue;
                }
                const int obj_cv = (m->is_const_method ? 1 : 0)
                    | (m->ast_back && m->ast_back->is_volatile_method ? 2 : 0);
                TypePtr pt = m->params[1]->type;
                if (pt && pt->kind == TypeKind::Struct) {
                    viable.push_back({m, true, 0, 0, obj_cv});
                    continue;
                }
                const int cv = pt && pt->kind == TypeKind::Reference
                    ? assign_param_referent_cv(*m) : -1;
                if (cv < 0) {
                    known = false;
                    continue;
                }
                int rank = 1;
                if (want_move) {
                    if (rref) rank = 2;
                    else if (cv != 1) continue;
                } else if (rref || (holder_copy_src == 1 && !(cv & 1))) {
                    continue;
                }
                viable.push_back({m, false, rank, cv, obj_cv});
            }
            if (known && !viable.empty()) {
                // +1: `a` is the better binding, -1: `b`, 0: neither.
                auto cmp_cv = [](int a, int b) {
                    if (a == b) return 0;
                    if ((a & b) == a) return 1;
                    if ((a & b) == b) return -1;
                    return 0;
                };
                auto beats = [&](const Cand& a, const Cand& b) {
                    const int o = cmp_cv(a.obj_cv, b.obj_cv);
                    int s = 0;
                    if (!a.by_value && !b.by_value) {
                        s = a.rank != b.rank ? (a.rank > b.rank ? 1 : -1)
                                             : cmp_cv(a.src_cv, b.src_cv);
                    }
                    return o >= 0 && s >= 0 && (o > 0 || s > 0);
                };
                for (const Cand& a : viable) {
                    bool best = true;
                    for (const Cand& b : viable) {
                        if (&a != &b && !beats(a, b)) {
                            best = false;
                            break;
                        }
                    }
                    if (best) return a.fn;
                }
                if (ambiguous) *ambiguous = true;
                return viable.front().fn;
            }
            if (want_move && move_op) return move_op;
            return copy_op;
        };
        auto deleting_subobject = [&](int kind) -> std::string {
            if (kind == kCopyAssign || kind == kMoveAssign) {
                const AssignDeletingMember dm = member_deleting_assign(c);
                if (!dm.name.empty()) {
                    std::string why = "member '";
                    why.append(dm.name.data(), dm.name.size());
                    why += dm.is_reference
                               ? "' is of reference type, so the implicit "
                               : "' is const, so the implicit ";
                    why += kind == kCopyAssign ? "copy" : "move";
                    why += " assignment operator is deleted"
                           " ([class.copy.assign]/7)";
                    return why;
                }
            }
            for (const Field& f : c->fields)
                if (kind == kCopyCtor && f.type && f.type->kind == TypeKind::Reference && f.type->ref_is_rvalue)
                    return "member '" + std::string(f.name) + "' is of rvalue reference type, so the implicit copy "
                           "constructor is deleted ([class.copy.ctor]/10)";
            for (std::size_t i = 0; i < c->fields.size(); ++i) {
                TypePtr ft = c->fields[i].type;
                while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
                if (!ft || ft->kind != TypeKind::Struct || !ft->class_def) {
                    continue;
                }
                Class* sub = ft->class_def;
                Function* pick = nullptr;
                bool sub_deleted = false;
                bool sub_ambiguous = false;
                const bool const_member = c->fields[i].is_const && !c->fields[i].is_mutable;
                const MovedByTemplate* const moved = kind == kMoveCtor || kind == kMoveAssign
                    ? moved_by_template(sub, kind == kMoveAssign, const_member) : nullptr;
                if (moved) {
                    sub_deleted = moved->chosen->unusable_from(st_.scope_for(c->ast_back));
                } else if (kind == kCopyCtor || kind == kMoveCtor) {
                    TypePtr st = module_->types.struct_of(sub);
                    // Same probe convention `build_body`'s `probe_for`
                    // uses: a bare `Struct` asks for the COPY ctor, a
                    // `Struct&&` for the MOVE ctor with the standard's
                    // own fallback to copy when there is no move ctor.
                    const std::vector<TypePtr> probe{
                        kind == kCopyCtor
                            ? st
                            : module_->types.reference_to(st, RefKind::RValue)};
                    // #2497 — a `const` member's source binds only a
                    // reference to const (`pick_effective_const_src`).
                    const callable_select::ConstSourceVeto const_src;
                    pick = const_member
                        ? callable_select::pick_constructor_by_types(
                              module_->target.info, sub, probe,
                              /*allow_udc=*/false, /*allow_explicit=*/true,
                              nullptr, nullptr, nullptr, &const_src)
                        : pick_constructor(sub, probe);
                    sub_deleted =
                        pick && callable_select::is_deleted_function(pick);
                } else {
                    // `best_assign_of` already models [over.match.oper]
                    // for the rvalue source: no move assignment ⇒ the
                    // COPY assignment operator is the candidate.
                    bool ambiguous = false;
                    pick = best_assign_of(sub, kind == kMoveAssign,
                                          &ambiguous);
                    if (ambiguous) {
                        sub_ambiguous = true;
                    } else if (pick) {
                        sub_deleted =
                            callable_select::is_deleted_function(pick);
                    } else {
                        // #1392 — NO `operator=` Function at all. That
                        // is not "trivial": [class.copy.assign]/2
                        // deletes the implicit copy assignment of a
                        // class that declares a move constructor or a
                        // move assignment operator, and the synthesis
                        // then builds nothing to find. The stamp made
                        // when `sub` itself was synthesized carries the
                        // verdict; a genuinely trivial class leaves it
                        // false and this stays the old no-op. Both
                        // assignment kinds read it: with no move
                        // assignment declared, an rvalue member also
                        // selects that deleted copy operator.
                        // #2906 — or the operator the subobject's
                        // assignment selects is a user-declared one whose
                        // constraints are not satisfied: overload
                        // resolution finds nothing viable, which deletes
                        // the defaulted operator ([class.copy.assign]/7).
                        sub_deleted = sub->implicit_copy_assign_deleted
                            || sub->copy_assign_constrained_out
                            || (kind == kMoveAssign
                                && sub->move_assign_constrained_out);
                    }
                }
                const bool is_base = i < c->field_origin.size()
                                     && c->field_origin[i] == sub;
                // #2964 — or the selected one is inaccessible from here:
                // `class M { M(M&&); … }` as a member deletes the
                // implicit move, which overload resolution then ignores.
                const bool sub_inaccessible = !sub_deleted && !sub_ambiguous
                    && selected_special_inaccessible(st_, c, sub, pick,
                                                     is_base);
                if (!sub_deleted && !sub_inaccessible && !sub_ambiguous) {
                    continue;
                }
                std::string why;
                if (is_base) {
                    why += "base class '";
                    why.append(sub->name.data(), sub->name.size());
                } else {
                    why += "member '";
                    why.append(c->fields[i].name.data(),
                               c->fields[i].name.size());
                    why += "' of type '";
                    why.append(sub->name.data(), sub->name.size());
                }
                if (sub_ambiguous) {
                    // D3 — /7.4: overload resolution "results in an
                    // ambiguity".
                    why += kind == kCopyAssign
                        ? "' has an ambiguous copy assignment"
                        : "' has an ambiguous move assignment";
                    return why;
                }
                why += sub_inaccessible ? "' has an inaccessible "
                                        : "' has a deleted ";
                why += kind == kCopyCtor     ? "copy constructor"
                       : kind == kMoveCtor   ? "move constructor"
                       : kind == kCopyAssign ? "copy assignment operator"
                                             : "move assignment operator";
                return why;
            }
            return std::string();
        };
        // A `= default`ed declaration that this rule deletes gets the
        // deletion INSTEAD of a memberwise body ([dcl.fct.def.default]
        // /5); an implicitly-declared one is kept as a deleted Function
        // instead of being discarded.
        auto mark_deleted = [&](Function* fn, const std::string& why) {
            fn->implicitly_deleted = true;
            fn->implicit_deleted_reason = why;
            fn->body = nullptr;
        };
        // What the walk above does not see: a union has a member whose own is not trivial, or the
        // destructor of a base class or a member is deleted or inaccessible ([class.copy.ctor]/10,
        // [class.copy.assign]/7).
        const Scope* const written = st_.scope_for(c->ast_back);
        // (A closure is judged above: what its lambda may call, it may copy.)
        const Declaration* const of_class = written && !class_is_closure(c) ? written->owning_decl : nullptr;
        const semantics::ConstructorFacts ctor_facts = semantics::constructor_facts(of_class, st_);
        const semantics::AssignmentOperatorFacts assign_facts = semantics::assignment_operator_facts(of_class, st_);
        const auto deletion = [&](int kind, bool known, bool deleted) {
            std::string why = deleting_subobject(kind);
            if (why.empty() && known && deleted)
                why = "that of a base class or a member cannot be called, or a union would have to call it";
            return why;
        };
        const std::string del_copy_ctor = deletion(kCopyCtor, ctor_facts.known,
            fill_copy ? ctor_facts.defaulted_copy_deleted : ctor_facts.implicit_copy_deleted);
        const std::string del_move_ctor = deletion(kMoveCtor, ctor_facts.known,
            fill_move ? ctor_facts.defaulted_move_deleted : !has_move && !ctor_facts.implicit_move_usable);
        const std::string del_copy_assign = deletion(kCopyAssign, assign_facts.known,
            fill_copy_assign ? assign_facts.defaulted_copy_deleted : assign_facts.implicit_copy_deleted);
        const std::string del_move_assign = deletion(kMoveAssign, assign_facts.known,
            fill_move_assign ? assign_facts.defaulted_move_deleted : !has_move_assign && !assign_facts.implicit_move_usable);

        // `*this = other`, of the whole object.
        auto copy_image = [&](Variable* this_v, Variable* other_v) -> IrNodePtr {
            const TypePtr self_t = module_->types.struct_of(c);
            auto dst_ref = make_node(IrKind::VarRef, *anchor);
            dst_ref->var_ref = this_v;
            dst_ref->type = this_v->type;
            auto dst = make_node(IrKind::UnaryOp, *anchor);
            dst->un_op = UnOp::Deref;
            dst->type = self_t;
            dst->children.push_back(std::move(dst_ref));
            // Reference param — VarRef auto-derefs, so LToR over
            // the bare VarRef reads the whole referent struct.
            auto src_ref = make_node(IrKind::VarRef, *anchor);
            src_ref->var_ref = other_v;
            src_ref->type = other_v->type;
            auto src_read = make_node(IrKind::LValueToRValue, *anchor);
            src_read->type = self_t;
            src_read->children.push_back(std::move(src_ref));
            auto assign = make_node(IrKind::Assign, *anchor);
            assign->type = self_t;
            assign->children.push_back(std::move(dst));
            assign->children.push_back(std::move(src_read));
            auto stmt = make_node(IrKind::ExprStmt, *anchor);
            stmt->children.push_back(std::move(assign));
            return stmt;
        };
        // ---- body builder ------------------------------------------
        // kind: 0 = default, 1 = copy, 2 = move. Copy/move bodies
        // start with one whole-object bitwise Assign (covers
        // scalars, arrays, virtual-base slots — exactly what the
        // old raw copy did), then overwrite each subobject whose
        // class has a callable copy/move ctor with a real ctor
        // Call. Default bodies emit ctor Calls only: zero-fill and
        // default member initializers are applied by the
        // interpreter's `default_value` before the ctor runs, and a
        // field WITH an initializer skips its default ctor per
        // [class.base.init]/9. Returns null when no subobject needs
        // a ctor call — the caller then leaves the class untouched.
        // `inh_base` / `inh_call` serve the inherited-constructor
        // synthesis at the bottom of this function: that base gets
        // the forwarding call `inh_call` builds instead of a default
        // ctor call, every other subobject is initialised exactly as
        // in the `kind == 0` (default) body ([class.inhctor.init]/1).
        // `inh_vbases` are the virtual bases the constructor was itself
        // inherited from on the way to `inh_base`: the most derived
        // object constructs them, with the same arguments (#3333).
        // #1161 — `owner_fn` is the Function this body is being built
        // FOR: above `kArrayMemberUnrollLimit` the array arm emits a
        // counted loop instead of N statements, and the loop's index
        // variables have to live in that function's `locals`.
        auto build_body = [&](Function* owner_fn, int kind, Variable* this_v,
                               Variable* other_v,
                               Variable* most_derived,
                               Class* inh_base = nullptr,
                               const InheritedCall* inh_call = nullptr,
                               bool keep_trivial = false,
                               const std::vector<Function*>* inh_vbases
                                   = nullptr) -> IrNodePtr {
            auto body = make_node(IrKind::Block, *anchor);
            bool any_call = false;
            bool any_nsdmi = false;   // #3173
            bool nsdmi_keeps = false;
            TypePtr self_t = module_->types.struct_of(c);
            // #2300 T7d-2a — a dynamic class is copied / moved MEMBERWISE
            // ([class.copy.ctor]/14), never as one whole-object image:
            // its vptrs are its constructor's to write (T7d-2b's
            // `InitVPtrs`), never a copy of the source's. Every slot that
            // gets no constructor call below gets its own store instead
            // (`copy_slot`).
            const bool memberwise = holds_vptr && kind != 0 && other_v;
            // `X(X&) = default;` copies from an object that is not const, and a `mutable` member never is.
            const bool from_nonconst = kind == 1 && other_v
                && object_type_constness(declared_type_node(other_v->ast_back)) == RefConst::NonConst;
            const auto source_of = [&](bool is_mutable) {
                return kind == 1 && (from_nonconst || is_mutable) ? RefConst::NonConst : RefConst::Const;
            };
            auto copy_slot = [&](std::size_t slot, TypePtr slot_t) {
                if (!memberwise || !slot_t) return;
                if (copy_union_slot(*body, this_v, other_v, c, slot, kind == 2)) return;
                IrNodePtr rhs;
                if (slot_t->kind == TypeKind::Reference) {
                    rhs = bind_ref(slot_lvalue(other_v, c, slot, slot_t, *anchor),
                                   slot_t, *anchor, RefBind::Initialise,
                                   /*the same member of another object:
                                     the same type*/ nullptr);
                } else {
                    rhs = make_node(IrKind::LValueToRValue, *anchor);
                    rhs->type = slot_t;
                    rhs->children.push_back(
                        slot_lvalue(other_v, c, slot, slot_t, *anchor));
                }
                if (!rhs) return;
                auto assign = make_node(IrKind::Assign, *anchor);
                assign->type = slot_t;
                assign->children.push_back(
                    slot_lvalue(this_v, c, slot, slot_t, *anchor));
                assign->children.push_back(std::move(rhs));
                // A CONSTRUCTING store (`trivial_bitwise` 0): a class slot
                // with no constructor to call is initialised by its image,
                // which is its trivial copy — never an assignment through
                // the fresh slot (a reference member would be written
                // through before it is bound, review r1 4a).
                auto stmt = make_node(IrKind::ExprStmt, *anchor);
                stmt->children.push_back(std::move(assign));
                body->children.push_back(std::move(stmt));
            };
            if (kind != 0 && other_v && !memberwise) {
                body->children.push_back(copy_image(this_v, other_v));
            }
            // It calls nothing of a member of a union.
            if (of_union) return keep_trivial ? std::move(body) : nullptr;
            auto probe_for = [&](Class* sub) -> TypePtr {
                if (kind == 0) return nullptr;
                TypePtr st = module_->types.struct_of(sub);
                // kind 1 = copy (probe with the bare value type),
                // kind 2 = move — and a move probes with `Sub&&`, so
                // `pick_constructor` prefers the subobject's MOVE
                // ctor. This states explicitly what the collapsed
                // `Reference` used to convey implicitly (the old
                // scorer read ANY reference-typed arg as an rvalue,
                // so subobject moves were already selected correctly);
                // the probe now says what it means.
                return kind == 1
                    ? st
                    : module_->types.reference_to(st, RefKind::RValue);
            };
            // #1012 — the array-member arm of the memberwise body:
            // append one ctor call per element of a class-typed array
            // field, index order, `&this->f[k]` (and `&other.f[k]` for
            // copy/move). Answers false — leaving today's behaviour —
            // when the element type has no callable ctor or the array
            // is unreasonably large.
            auto array_member_calls = [&](std::size_t fidx,
                                          TypePtr ft) -> bool {
                std::vector<std::uint32_t> dims;
                TypePtr elem = ft;
                while (elem && elem->kind == TypeKind::Array) {
                    dims.push_back(elem->array.size);
                    elem = elem->array.elem;
                }
                if (!elem || elem->kind != TypeKind::Struct
                    || !elem->class_def) return false;
                // #1012 round 2 — the size bound and the "is there an
                // element ctor at all" question belong to the one
                // predicate the interpreter is stamped from; asking it
                // here is what keeps the two sides from disagreeing.
                //
                // #1158 — but that predicate is the DEFAULT-construction
                // question, and only the kind-0 body asks it. It demands
                // a callable DEFAULT ctor on the element (the prologue
                // emitter calls one) and answers for the whole class at
                // once, because it doubles as the stamp the
                // interpreter's #787 eager fill reads. A COPY or MOVE
                // constructs each element from the CORRESPONDING element
                // of the source ([class.copy.ctor]/14 — direct-
                // initialisation, element by element); no default ctor
                // is involved, so gating kind 1/2 on it was wrong.
                // `struct W { Inner a[2]; };` with an `Inner` that has
                // no default ctor got no per-element call, `build_body`
                // then found no subobject needing one and returned null,
                // and the class ended up with NO synthesized copy ctor
                // at all — a bitwise image, silent before the #1050 B8
                // decline flip and a loud refusal after it. What a
                // copy/move genuinely needs is only the unroll bound and
                // a callable copy/move ctor on the element, asked PER
                // FIELD (a sibling array field's missing default ctor is
                // none of this field's business).
                std::size_t extents = 1;
                bool zero_dim = false;
                for (std::uint32_t d : dims) {
                    if (d == 0) { zero_dim = true; break; }
                    extents *= static_cast<std::size_t>(d);
                }
                // #1161 — above the unroll bound this does NOT decline: it
                // emits a counted LOOP instead of `extents` statements
                // (below). Declining a copy here left `struct W { I
                // a[5000]; }` with no synthesized copy ctor at all,
                // which the #1050 B8 flip then refuses at a declared
                // object — a valid program (`W w2 = w;`, 42 under clang
                // and under the pre-flip compiler) turned into a trap
                // at 4097 elements while 4096 ran. The bound is about
                // how much IR to EMIT, never about what C++ means.
                const bool within_bound =
                    !zero_dim && extents <= kArrayMemberUnrollLimit;
                const bool gate = kind == 0 ? array_field_lowerable(c, fidx)
                                            : !zero_dim;
                const bool const_src = kind != 0 && fidx < c->fields.size()
                    && c->fields[fidx].is_const && !c->fields[fidx].is_mutable;
                Function* ec = !gate ? nullptr
                    : pick_for_body(elem->class_def, probe_for(elem->class_def), kind, const_src,
                                    source_of(fidx < c->fields.size() && c->fields[fidx].is_mutable));
                if (!ec) {
                    // A kind-0 (default) decline is the one that would
                    // leave the elements unconstructed, so it raises
                    // the sticky veto the stamp reads — this pass runs
                    // before the stamp and is the only emitter whose
                    // answer the stamp cannot re-derive. A copy/move
                    // decline just falls back to the blanket bitwise
                    // Assign, which is correct either way.
                    if (kind == 0) {
                        c->array_field_ctor_declined.resize(c->fields.size());
                        c->array_field_ctor_declined[fidx] = true;
                    }
                    return false;
                }
                std::size_t total = 1;
                for (std::uint32_t d : dims) {
                    total *= static_cast<std::size_t>(d);
                }
                TypePtr idx_t = module_->types.int_t(::target::IntKind::Int);
                TypePtr elem_ptr = module_->types.pointer_to(elem);
                auto elem_addr = [&](Variable* obj,
                                     std::size_t flat) -> IrNodePtr {
                    IrNodePtr cur = slot_lvalue(obj, c, fidx, ft, *anchor);
                    std::size_t rest = flat;
                    std::vector<std::size_t> ix(dims.size());
                    for (std::size_t d = dims.size(); d > 0; --d) {
                        ix[d - 1] = rest % dims[d - 1];
                        rest /= dims[d - 1];
                    }
                    for (std::size_t d = 0; d < dims.size(); ++d) {
                        TypePtr cur_t = cur->type;
                        TypePtr next_t =
                            (cur_t && cur_t->kind == TypeKind::Array)
                                ? cur_t->array.elem : nullptr;
                        auto subs = make_node(IrKind::Subscript, *anchor);
                        subs->type = next_t;
                        subs->children.push_back(std::move(cur));
                        auto k = make_node(IrKind::IntConst, *anchor);
                        k->int_value = static_cast<std::int64_t>(ix[d]);
                        k->type = idx_t;
                        subs->children.push_back(std::move(k));
                        cur = std::move(subs);
                    }
                    auto addr = make_node(IrKind::UnaryOp, *anchor);
                    addr->un_op = UnOp::AddrOf;
                    addr->type = elem_ptr;
                    addr->children.push_back(std::move(cur));
                    return addr;
                };
                // #1161 — above the unroll bound: a loop, with the same
                // calls in the same order.
                if (!within_bound) {
                    if (!owner_fn) return false;
                    const auto addr_at = [&](Variable* obj, Variable* n) {
                        auto addr = make_node(IrKind::UnaryOp, *anchor);
                        addr->un_op = UnOp::AddrOf;
                        addr->type = elem_ptr;
                        addr->children.push_back(
                            element_at([&] { return slot_lvalue(obj, c, fidx, ft, *anchor); }, n, *anchor));
                        return addr;
                    };
                    body->children.push_back(build_elements_in_loop(
                        *owner_fn, [&] { return slot_lvalue(this_v, c, fidx, ft, *anchor); }, ft,
                        [&](Variable* n) {
                            return call_stmt(ec, addr_at(this_v, n), kind == 0 ? nullptr : addr_at(other_v, n),
                                             /*subobject=*/false, *anchor, owner_fn);
                        },
                        *anchor));
                    return true;
                }
                for (std::size_t f = 0; f < total; ++f) {
                    IrNodePtr src_addr =
                        (kind == 0) ? nullptr : elem_addr(other_v, f);
                    body->children.push_back(call_stmt(
                        ec, elem_addr(this_v, f), std::move(src_addr),
                        /*subobject=*/false, *anchor, owner_fn));
                }
                return true;
            };
            // Virtual bases, most-derived-object guard mirroring
            // `build_ctor_mem_init_prologue` Phase 1. A copy/move
            // ([class.copy.ctor]/14) constructs each virtual base from
            // the source's — the blanket Assign above only replicated
            // its bytes, so a virtual base's own copy/move ctor never
            // ran (`V(const V& o) : v(o.v * 10)` reached through an
            // implicit `D(const D&)` copied `v` unchanged).
            if (!c->virtual_subobjects.empty() && most_derived) {
                auto vb_block = make_node(IrKind::Block, *anchor);
                for (Class* vb : c->virtual_subobjects) {
                    if (!vb) continue;
                    Function* inh_vc = nullptr;
                    if (inh_vbases)
                        for (Function* f : *inh_vbases)
                            if (f->owning_class == vb) inh_vc = f;
                    if (inh_call && (vb == inh_base || inh_vc)) {
                        // A virtual base whose ctors this class
                        // inherits: forward to it here, still under
                        // the most-derived guard — a non-most-derived
                        // subobject must not re-initialise it
                        // ([class.inhctor.init]/1, [class.base.init]/7).
                        std::size_t islot = base_slot_of(c, vb);
                        if (islot == SIZE_MAX) continue;
                        vb_block->children.push_back((*inh_call)(islot, inh_vc));
                        stamp_inits_slot(*vb_block, islot);    // #3236
                        continue;
                    }
                    Function* vc = pick_for_body(vb, probe_for(vb), kind, false, source_of(false));
                    if (!vc) {
                        // #2300 T7d-2a — a virtual base with no
                        // constructor: its image, under the same guard.
                        std::size_t vs = base_slot_of(c, vb);
                        if (memberwise && vs != SIZE_MAX) {
                            IrNodePtr saved = std::move(body);
                            body = make_node(IrKind::Block, *anchor);
                            copy_slot(vs, module_->types.struct_of(vb));
                            for (auto& st : body->children)
                                vb_block->children.push_back(std::move(st));
                            body = std::move(saved);
                            stamp_inits_slot(*vb_block, vs);   // #3236
                        }
                        continue;
                    }
                    std::size_t slot = base_slot_of(c, vb);
                    if (slot == SIZE_MAX) continue;
                    TypePtr vbt = module_->types.struct_of(vb);
                    IrNodePtr vsrc = (kind == 0)
                        ? nullptr
                        : slot_addr(other_v, c, slot, vbt, *anchor);
                    vb_block->children.push_back(call_stmt(
                        vc, slot_addr(this_v, c, slot, vbt, *anchor),
                        std::move(vsrc), /*subobject=*/true, *anchor, owner_fn));
                    // #3236 — [except.ctor]/3: each virtual base's
                    // statement carries its slot, as in the mirror
                    // `build_ctor_mem_init_prologue` Phase 1 (#2483), so
                    // `ladder_vbase_block` destroys the virtual bases
                    // already built when a later one's constructor throws.
                    stamp_inits_slot(*vb_block, slot);
                }
                if (!vb_block->children.empty()) {
                    auto cond = make_node(IrKind::VarRef, *anchor);
                    cond->var_ref = most_derived;
                    cond->type = most_derived->type;
                    auto if_stmt = make_node(IrKind::If, *anchor);
                    if_stmt->children.push_back(std::move(cond));
                    if_stmt->children.push_back(std::move(vb_block));
                    body->children.push_back(std::move(if_stmt));
                    // #764 — one shared boundary for the virtual
                    // bases, keyed on the first one's slot; see the
                    // mirror stamp in `build_ctor_mem_init_prologue`.
                    stamp_inits_slot(*body, base_slot_of(
                        c, c->virtual_subobjects.front()));
                    any_call = true;
                }
            }
            // Direct non-virtual bases, declaration order.
            for (std::size_t bi = 0; bi < c->bases.size(); ++bi) {
                Class* b = c->bases[bi];
                if (!b) continue;
                if (bi < c->base_is_virtual.size()
                    && c->base_is_virtual[bi]) continue;
                if (inh_call && b == inh_base) {
                    std::size_t islot = base_slot_of(c, b);
                    if (islot == SIZE_MAX) continue;
                    body->children.push_back((*inh_call)(islot, nullptr));
                    stamp_inits_slot(*body, islot);
                    any_call = true;
                    continue;
                }
                Function* bc = pick_for_body(b, probe_for(b), kind, false, source_of(false));
                if (!bc) {
                    // #2300 T7d-2a — a base with no constructor to call
                    // (a non-dynamic class: a dynamic one always has
                    // them) is copied as its image.
                    std::size_t bs = base_slot_of(c, b);
                    if (bs != SIZE_MAX) {
                        copy_slot(bs, module_->types.struct_of(b));
                        if (memberwise) stamp_inits_slot(*body, bs);
                    }
                    continue;
                }
                std::size_t slot = base_slot_of(c, b);
                if (slot == SIZE_MAX) continue;
                TypePtr bt = module_->types.struct_of(b);
                IrNodePtr src_addr = (kind == 0)
                    ? nullptr
                    : slot_addr(other_v, c, slot, bt, *anchor);
                body->children.push_back(call_stmt(
                    bc, slot_addr(this_v, c, slot, bt, *anchor),
                    std::move(src_addr), /*subobject=*/true, *anchor, owner_fn));
                stamp_inits_slot(*body, slot);
                any_call = true;
            }
            // Own class-typed fields, declaration order.
            for (std::size_t i = 0; i < c->fields.size(); ++i) {
                if (i < c->field_origin.size()
                    && c->field_origin[i] != c) continue;
                // #2095 — a coroutine frame member its spilled local's
                // declaration constructs in place: not default-built here.
                if (kind == 0 && c->fields[i].constructed_by_owner) continue;
                // #787 — a member with a default member initializer
                // takes it instead of a default ctor call ([class.
                // base.init]/9.2), at this declaration-order position
                // and after the base ctors above. The node is inert
                // unless `nsdmi_ctor_owned` is set — this pass runs
                // BEFORE that flag is computed, and a class whose
                // storage build still evaluates the initializer
                // eagerly must not get it applied twice.
                if (kind == 0 && i < c->field_init_ast.size()
                    && c->field_init_ast[i]) {
                    auto ni = make_node(IrKind::NsdmiInit, *anchor);
                    ni->class_ref = c;
                    ni->field_index = static_cast<std::uint32_t>(i);
                    ni->var_ref = this_v;
                    body->children.push_back(std::move(ni));
                    stamp_inits_slot(*body, i);
                    any_nsdmi = true;
                    nsdmi_keeps = nsdmi_keeps || initializer_needs_a_constructor(c->fields[i].type)
                        || initializer_has_a_place(*c->field_init_ast[i], [&](const Declaration& d) {
                               return decl_usable_in_constant_expr(d);
                           });
                    continue;
                }
                TypePtr ft = c->fields[i].type;
                // #1012 — an ARRAY member of class type is `N`
                // subobjects: the memberwise body must construct each
                // one ([class.base.init]/9 through [dcl.init]/7). Only
                // a `Struct` field was recognised, so `struct Pair { T
                // a[2]; }; Pair p;` ran NO constructor for either
                // element while `~Pair` (once it destroys them, this
                // commit's other half) would run TWO destructors —
                // a dtor without a ctor. Elements are built in index
                // order and the whole field shares ONE #764 unwind
                // boundary (a partially built array is the #966
                // throw-path gap, unchanged here).
                if (ft && ft->kind == TypeKind::Array) {
                    if (!array_member_calls(i, ft)) {
                        copy_slot(i, ft);
                        continue;
                    }
                    stamp_inits_slot(*body, i);
                    any_call = true;
                    continue;
                }
                if (!ft || ft->kind != TypeKind::Struct
                    || !ft->class_def) {
                    copy_slot(i, ft);
                    continue;
                }
                const bool const_src = kind != 0 && i < c->fields.size()
                    && c->fields[i].is_const && !c->fields[i].is_mutable;
                Function* fc = pick_for_body(ft->class_def, probe_for(ft->class_def), kind, const_src,
                                             source_of(c->fields[i].is_mutable));
                if (!fc) {
                    copy_slot(i, ft);
                    continue;
                }
                IrNodePtr src_addr = (kind == 0)
                    ? nullptr
                    : slot_addr(other_v, c, i, ft, *anchor);
                body->children.push_back(call_stmt(
                    fc, slot_addr(this_v, c, i, ft, *anchor),
                    std::move(src_addr), /*subobject=*/false, *anchor, owner_fn));
                stamp_inits_slot(*body, i);
                any_call = true;
            }
            // #1384 — a copy/move body with no subobject call is the
            // blanket bitwise `Assign` and nothing else: the TRIVIAL
            // member, whose effect the built-in bitwise semantics
            // already express, so it is normally discarded and the
            // class keeps no Function for it. `keep_trivial` is the one
            // shape where discarding it is wrong — see the copy/move
            // arms below.
            //
            // #3173 — a default member initializer is not trivial: it is
            // code that runs at its declaration-order position and may
            // throw. Without a body the class keeps no constructor, its
            // initializers run in the storage build, and a throw there
            // has no unwind: the object's destructor ran whole —
            // `struct N { T a = T(1); T u = T(9); };` destroyed `u`,
            // whose initializer threw. When destroying the object runs
            // anything, the body stays, so the `NsdmiInit` statements
            // get the #764 ladder and the declaration the #696 guard,
            // as a `= default` constructor's always did. It stays too when
            // an initializer may bind temporaries that live until the
            // constructor exits (`lower_extending_initializers`), and when
            // one runs code.
            if (!any_call && !keep_trivial && !dynamic
                && !(any_nsdmi && (nsdmi_keeps || class_needs_destruction(c)))) {
                return nullptr;
            }
            return body;
        };

        // ---- synthesized-Function factory --------------------------
        // Mirrors `collect_one_constructor` minus the AST wiring: no
        // `fn_ast_to_ir_` entry, no `pending_bodies_` job (the body
        // is built right here). `ast_back` is the ClassDecl — the
        // callsite guards accept it (it is neither a `CtorDecl` nor
        // `is_defaulted`).
        auto new_ctor_fn = [&](bool with_other,
                                bool other_is_rref) -> Function* {
            auto fn = std::make_unique<Function>();
            fn->name = c->leaf;   // #1037
            fn->return_type = module_->types.void_t();
            fn->is_constructor = true;
            fn->owning_class = c;
            fn->start_loc = c->start_loc;
            fn->ast_back = anchor;
            fn->implicitly_declared = true;   // #2075
            auto this_var = std::make_unique<Variable>();
            this_var->name = st_.intern("this");
            this_var->type = module_->types.pointer_to(
                module_->types.struct_of(c));
            this_var->start_loc = c->start_loc;
            this_var->ast_back = anchor;
            fn->params.push_back(std::move(this_var));
            if (with_other) {
                auto ov = std::make_unique<Variable>();
                ov->name = st_.intern("__other");
                // The move ctor's parameter is `C&&`, the copy ctor's
                // is `C&`, and the TYPE now says so. This used to be a
                // flag on the Variable (`is_rvalue_ref_param`, #466)
                // because a synthesized param has no ParamDecl AST for
                // the old peek-back to read.
                ov->type = module_->types.reference_to(
                    module_->types.struct_of(c),
                    other_is_rref ? RefKind::RValue : RefKind::LValue);
                ov->start_loc = c->start_loc;
                fn->params.push_back(std::move(ov));
            }
            Function* raw = fn.get();
            c->methods.push_back(raw);
            module_->functions.push_back(std::move(fn));
            return raw;
        };
        // Discard a just-created Function whose body turned out
        // empty (both containers were only appended to).
        auto discard_last_fn = [&]() {
            c->methods.pop_back();
            module_->drop_last_function();
        };
        auto add_most_derived = [&](Function* fn) -> Variable* {
            auto md = std::make_unique<Variable>();
            md->name = st_.intern("__most_derived");
            md->type = module_->types.bool_t();
            md->start_loc = c->start_loc;
            md->ast_back = anchor;
            fn->most_derived_local = md.get();
            fn->locals.push_back(std::move(md));
            return fn->most_derived_local;
        };
        // The guard a synthesized copy/move ctor needs for its virtual
        // bases' copy/move calls; none when the class has no virtual
        // base (the body then never reads it).
        auto vbase_guard = [&](Function* fn) -> Variable* {
            return c->virtual_subobjects.empty() ? nullptr
                                                 : add_most_derived(fn);
        };

        // ---- default ctor ------------------------------------------
        // [class.default.ctor]/1: implicitly declared only when the class
        // declares NO constructor — a constructor TEMPLATE counts (#2118:
        // `template<class... A> B(A&&...)` is what `B b;` / `new B` call,
        // with an empty pack). It has no `Function` here until something
        // instantiates it, so the scan above cannot see it.
        if (!has_any_ctor && callable_select::class_declares_ctor_template(c)) {
            has_any_ctor = true;
        }
        // #2956 — [class.default.ctor]/2: a defaulted default constructor
        // is DEFINED AS DELETED when the default constructor of a member
        // (an array member's element type included) that has no default
        // member initializer is inaccessible from it — `struct H { D d; };`
        // with a private `D()`: `H h;` is ill-formed, where the memberwise
        // body below used to call `D()` from `H`. Judged by the #2940
        // verdict from this class's own scope, so a member class with
        // friends, a base, and an anonymous union's or struct's members
        // are not judged.
        auto inaccessible_member_default = [&]() -> std::string {
            const Scope* self = st_.scope_for(anchor);
            if (!self) return {};
            for (std::size_t i = 0; i < c->fields.size(); ++i) {
                if (i < c->field_origin.size() && c->field_origin[i] != c) continue;
                if (c->fields[i].constructed_by_owner || c->fields[i].anon_anchor) continue;
                if (i < c->field_init_ast.size() && c->field_init_ast[i]) continue;
                TypePtr ft = c->fields[i].type;
                while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
                if (!ft || ft->kind != TypeKind::Struct || !ft->class_def) continue;
                Function* dc = pick_constructor(ft->class_def, std::size_t{0});
                if (!dc || !inaccessible_ctor_declaration(*dc, self)) continue;
                std::string why = "member '";
                why.append(c->fields[i].name.data(), c->fields[i].name.size());
                why += "' of type '";
                why.append(ft->class_def->name.data(), ft->class_def->name.size());
                why += "' has an inaccessible default constructor";
                return why;
            }
            return {};
        };
        // #2963 — the second build of a move that calls a template.
        const auto rebuilt_move = [&](bool assign) -> Function* {
            for (const PendingMove& m : rebuild_moves_)
                if (m.cls == c && m.assign == assign && m.function->params.size() == 2) return m.function;
            return nullptr;
        };
        if (Function* const fn = rebuilt_move(false)) {
            if (IrNodePtr body = build_body(fn, 2, fn->params[0].get(), fn->params[1].get(),
                                            fn->most_derived_local, nullptr, nullptr, /*keep_trivial=*/true))
                fn->body = std::move(body);
        }
        // #2994 — the second build of a default constructor
        // `complete_pending_default_ctors` found odr-used: the subobjects'
        // constructor-template specialisations now exist, so the body
        // picks them like any concrete default constructor.
        if (auto rb = rebuild_default_ctors_.find(c);
            rb != rebuild_default_ctors_.end()) {
            Function* fn = rb->second;
            rebuild_default_ctors_.erase(rb);
            if (IrNodePtr body = build_body(
                    fn, 0, fn->params[0].get(), nullptr,
                    fn->most_derived_local, nullptr, nullptr,
                    /*keep_trivial=*/true)) {
                fn->body = std::move(body);
            }
        }
        // #2994 — [class.base.init]/9: a subobject whose only default
        // constructor is a constructor TEMPLATE has no `Function` to call
        // until the template is instantiated, which happens only when this
        // default constructor is odr-used ([class.default.ctor]/4,
        // [temp.inst]/11) — `complete_pending_default_ctors`, after the
        // bodies are lowered. Keep the constructor (an empty body is not
        // trivial here) so a use of it is a call the walk can see.
        auto has_template_subobjects = [&]() {
            return !template_default_subobjects(c).empty();
        };
        // [namespace.udecl]/16: with `using B::B;` an object of a class whose own constructors all take arguments
        // calls the default constructor of `B`, and the rest is initialized like by an implicit one
        // ([class.inhctor.init]/1). (One with default arguments has a forwarder, below.)
        const auto inherits_default = [&](const Declaration*& constructor) {
            const Scope* const self = st_.scope_for(anchor);
            if (!self || !self->owning_decl) return false;
            const InheritedDefaultConstructor found = inherited_default_constructor(*self->owning_decl, st_);
            constructor = found.constructor;
            return found.base && !found.has_parameters && !(constructor && constructor->is_template);
        };
        if (of_union) {
            // Its default constructor calls none of a member.
        } else if (fill_default) {
            if (std::string why = inaccessible_member_default(); !why.empty()) {
                mark_deleted(fill_default, why);   // #2956
            } else {
                // #2287 — a declared defaulted constructor is still
                // callable when its memberwise body is empty. Keeping that
                // body lets enclosing classes select it through the
                // ordinary ctor route; a body-less declaration instead
                // makes their value-init fail.
                fill_default->body = build_body(
                    fill_default, 0, fill_default->params[0].get(), nullptr,
                    fill_default->most_derived_local, nullptr, nullptr,
                    /*keep_trivial=*/true);
                if (fill_default->body) {
                    fill_default->synth_default_ctor_body = true;   // #787
                    if (has_template_subobjects()) {
                        pending_default_ctors_.emplace_back(c, fill_default);
                    }
                }
            }
        } else if (!has_any_ctor && capturing_closure) {
            // /13 — no default constructor. Before #1147 the closure
            // got the memberwise one and `decltype(c) x;` silently
            // default-built the capture fields.
            delete_special(new_ctor_fn(false, false), NodeKind::CtorDecl,
                           "a closure type with captures has no default "
                           "constructor");
        } else if (const Declaration* inherited = nullptr; !has_any_ctor
                   || (!has_default && inherits_default(inherited))) {   // not again where an earlier run made it
            if (std::string why = inaccessible_member_default(); !why.empty()) {
                mark_deleted(new_ctor_fn(false, false), why);   // #2956
            } else {
                const bool template_subobjects = has_template_subobjects();
                Function* fn = new_ctor_fn(false, false);
                fn->is_explicit = inherited && inherited->is_explicit;
                Variable* md = add_most_derived(fn);
                // Beside constructors with arguments the class is known to have one by its function only.
                fn->body = build_body(fn, 0, fn->params[0].get(), nullptr, md,
                                      nullptr, nullptr,
                                      /*keep_trivial=*/template_subobjects || has_any_ctor);
                if (!fn->body) {
                    discard_last_fn();
                } else {
                    fn->synth_default_ctor_body = true;             // #787
                    if (template_subobjects) {
                        pending_default_ctors_.emplace_back(c, fn);  // #2994
                    }
                }
            }
        }

        // The body builder reads the source through the param's
        // Reference auto-deref; a fill candidate whose param type
        // didn't lower to a Reference would mismatch the callsite's
        // bind_ref/to_rvalue split — leave those on the bitwise
        // path.
        auto fillable = [](Function* f) {
            return f && f->params.size() >= 2 && f->params[1]
                && f->params[1]->type
                && f->params[1]->type->kind == TypeKind::Reference;
        };

        // #1384 — the ONE shape in which a TRIVIAL implicit copy/move
        // constructor must be kept as a real Function instead of being
        // discarded: the special member of the OPPOSITE category is
        // DEFINED AS DELETED (the rule right above, #1337). Both are
        // declared ([class.copy.ctor]/7 and /8 — a class with neither a
        // user copy/move ctor, nor a user copy/move assignment, nor a
        // user destructor gets both), so `pick_constructor` must be
        // able to find EITHER and let [over.ics.rank] choose: an rvalue
        // source selects the move, an lvalue the copy. Discard the
        // trivial one and the deleted one is the only self-reference
        // candidate left, so every use of a VALID program is refused —
        // `struct B { B(const B&) = delete; B(B&&) = default; };
        // struct D { B b; int w; };` could not be moved AT ALL
        // (`new D(D{…})`, `v.push_back(D{…})`, `D d2 =
        // static_cast<D&&>(d);` all reported "call to deleted
        // constructor 'D'" where clang runs them). The kept body is the
        // blanket bitwise `Assign`, which IS the trivial member's
        // effect, so nothing about the semantics changes — only that
        // the pick has the candidate C++ says is there. Asked on the
        // OPPOSITE deletion only, so no other class gains a Function —
        // and only when that opposite member is DECLARED here (the two
        // arms' own conditions, restated), because a `del_*` string is
        // computed for every class whether or not the member it would
        // delete exists: a user-declared move ctor, say, leaves no
        // implicit copy for the rule to delete and must not make the
        // move non-trivial.
        // Round 3 (#1370 r2 review): ONLY the deleted-COPY side keeps
        // its trivial opposite. A defaulted MOVE that the rule deletes
        // is IGNORED by overload resolution ([class.copy.ctor]/10,
        // [class.copy.assign]/9 — "in all contexts"), so it is never a
        // candidate at all: the arms below DISCARD it instead of
        // marking it, and the trivial copy beside it is discarded as
        // it always was (the bitwise fallback IS the trivial copy).
        // `struct B { B(const B&) = default; B(B&&) = delete; };
        // struct D { B b; int w; };` is move-constructible — the copy
        // is selected — exactly as clang answers.
        const bool copy_declared = fill_copy || (!has_copy && !has_move);
        const bool keep_trivial_move =
            copy_declared && !del_copy_ctor.empty();
        // #2835 / #1141 — a `= default`ed copy / move constructor stays a
        // member of the class's overload set whatever its body, so when
        // the class is passed by address for a USER-PROVIDED copy / move
        // constructor (`class_has_nontrivial_copy_or_move`: `C(C&&) { … }`
        // beside `C(const C&) = default;`, or a copy ctor defaulted OUT
        // OF LINE, which is itself user-provided) the funnel calls the
        // one a source selects and refuses a body-less one ("no callable
        // copy constructor") instead of imaging it. Its trivial body is
        // the blanket bitwise `Assign` — exactly its effect — so keep it
        // there. A class trivial for calls keeps discarding it, as before.
        const bool keep_trivial_defaulted =
            (fill_copy || fill_move) && class_has_nontrivial_copy_or_move(c);
        // [class.copy.ctor]/10: a user `= default`ed move member the
        // rule deletes stays a Function of the module (its AST is a
        // real CtorDef / FuncDef and the body pass knows the marked
        // shape) but leaves the class's overload set.
        auto ignore_defaulted_deleted = [&](Function* fn,
                                            const std::string& why) {
            mark_deleted(fn, why);
            auto& ms = c->methods;
            ms.erase(std::remove(ms.begin(), ms.end(), fn), ms.end());
        };

        // ---- copy ctor ---------------------------------------------
        // A user move ctor deletes the implicit copy per
        // [class.copy.ctor]/6, and so does a user move assignment
        // (#2288). The copy is still DECLARED — a deleted candidate
        // that takes part in overload resolution ([dcl.fct.def.delete]
        // /2), so an lvalue source selects it and is refused, and
        // enclosing bases/members propagate the deletion through
        // `deleting_subobject`, never a bitwise copy.
        // #2911 — the user-move-CONSTRUCTOR half used to synthesize
        // nothing at all (the arm below is gated on `!has_move`), so
        // `struct M { M(M&&); }; M b(a);` found no copy candidate and
        // copied `a` bitwise. Asked of the USER-declared move ctor
        // (#2075): an earlier run's own implicit move is no reason. A
        // class with a one-argument constructor template gets it too
        // (#2179): a template binding an lvalue source better than the
        // deleted `const C&` (`template<class T> C(T&&)`, `C&`) wins over
        // it in the pick (`prefer_same_class_ctor_template`).
        const bool copy_deleted_by_move_ctor = !has_copy && user_move_ctor;
        if (fill_copy) {
            if (!del_copy_ctor.empty()) {
                mark_deleted(fill_copy, del_copy_ctor);   // #1337
            } else if (fillable(fill_copy)) {
                fill_copy->body = build_body(
                    fill_copy, 1, fill_copy->params[0].get(),
                    fill_copy->params[1].get(),
                    fill_copy->most_derived_local, nullptr, nullptr,
                    keep_trivial_defaulted);
            }
        } else if (!has_copy && (!has_move || copy_deleted_by_move_ctor)) {
            Function* fn = new_ctor_fn(true, false);
            if (copy_deleted_by_move_ctor) {
                mark_deleted(fn, "a user-declared move constructor "
                                 "deletes the implicit copy constructor");
            } else if (user_move_assign) {
                mark_deleted(fn, "a user-declared move assignment operator "
                                 "deletes the implicit copy constructor");
            } else if (!del_copy_ctor.empty()) {
                mark_deleted(fn, del_copy_ctor);          // #1337
            } else {
                const bool keep_trivial = std::any_of(c->fields.begin(), c->fields.end(),
                    [&](const Field& f) { return is_moved_by_template(c, f); });
                fn->body = build_body(fn, 1, fn->params[0].get(),
                                      fn->params[1].get(),
                                      vbase_guard(fn), nullptr, nullptr, keep_trivial);
                if (!fn->body) discard_last_fn();
            }
        }

        // ---- move ctor ---------------------------------------------
        // [class.copy.ctor]/8 — either user-declared assignment operator
        // also suppresses the implicit move constructor (#2288).
        if (fill_move) {
            if (!del_move_ctor.empty()) {
                // [class.copy.ctor]/10 — ignored by overload resolution.
                ignore_defaulted_deleted(fill_move, del_move_ctor);
            } else if (fillable(fill_move) && !wait_for_moving_templates(c, fill_move, /*assign=*/false)) {
                fill_move->body = build_body(
                    fill_move, 2, fill_move->params[0].get(),
                    fill_move->params[1].get(),
                    fill_move->most_derived_local, nullptr, nullptr,
                    keep_trivial_move                     // #1384
                        || keep_trivial_defaulted);
            }
        } else if (!has_move && !has_copy && !has_own_dtor
                   && !user_copy_assign && !user_move_assign) {
            Function* fn = new_ctor_fn(true, true);
            c->implicit_move_ctor_deleted = !del_move_ctor.empty();  // #2964
            if (!del_move_ctor.empty()) {
                // [class.copy.ctor]/10 — a defaulted move constructor
                // defined as deleted is ignored by overload resolution
                // in ALL contexts: the class keeps NO Function for it,
                // an rvalue source falls to the copy constructor (the
                // #1370 round-2 review's mirror: `B(const B&) =
                // default; B(B&&) = delete;` inside `D` — clang runs
                // every rvalue use of `D`, and so did main).
                discard_last_fn();
            } else {
                Variable* const most_derived = vbase_guard(fn);
                if (!wait_for_moving_templates(c, fn, /*assign=*/false)) {
                    fn->body = build_body(fn, 2, fn->params[0].get(),
                                          fn->params[1].get(), most_derived,
                                          nullptr, nullptr,
                                          keep_trivial_move);  // #1384
                    if (!fn->body) discard_last_fn();
                }
            }
        }

        // ---- copy / move assignment (#470) -------------------------
        // Unlike the ctor bodies there is NO whole-object bitwise
        // seed: overwriting `this->m`'s payload with the source's
        // before calling `m`'s `operator=` would turn that call into
        // an aliased self-copy (it would read the source's buffer
        // through its own `_data`). Instead every slot is handled
        // exactly once, in declaration order: a slot whose class has
        // a callable `operator=` gets the method call, every other
        // slot (scalars, arrays, PODs, base/vb slots without one)
        // gets a bitwise Assign — the pre-#470 semantics for it.
        // #1403 / #1407 — ONE selection, shared with the deletion
        // classifier: the operator this body calls for a subobject is
        // exactly the one `best_assign_of` says would be SELECTED for
        // it ([class.copy.assign]/1-2, `assign_param_is_self`: `X`,
        // `X&`, `const X&` …), plus the filter that separates "has a
        // body to call" from "declared only". Before this the two
        // pickers disagreed on the BY-VALUE `operator=(X)` (the
        // copy-and-swap idiom): the classifier counted it (#1392 r2)
        // while this one did not, because the Call built below passed
        // the source SLOT'S ADDRESS ("the param is a Reference") — so
        // the subobject silently got the memberwise bitwise `Assign`
        // and the user's operator never ran (#1403 for a member; for a
        // BASE the whole synthesized body then had no call at all, was
        // discarded, and `d1 = d2` bound the BASE's own
        // `operator=(B)`, which assigns the base and LOSES every
        // derived member — #1407). The argument is now built through
        // the ownership funnel below, so the by-value spelling is
        // selectable here too.
        auto find_own_assign = [&](Class* f, bool want_move)
                -> Function* {
            if (want_move)
                if (const MovedByTemplate* t = moved_by_template(f, /*assign=*/true, /*is_const=*/false))
                    return t->function;
            Function* m = best_assign_of(f, want_move);
            if (!m) return nullptr;
            // #2075 — `has_pending_definition`: an operator declared
            // in-class and defined OUT OF LINE has an in-class
            // `FuncDecl` and no body yet, and is as callable as an
            // in-class definition.
            const bool callable = m->body
                || (m->has_pending_definition
                    && !(m->ast_back && m->ast_back->is_deleted))
                || (m->ast_back
                    && m->ast_back->kind == NodeKind::FuncDef
                    && !m->ast_back->is_deleted);
            return callable ? m : nullptr;
        };
        // Is `op`'s source parameter the BY-VALUE spelling
        // `operator=(X)`? Then the argument is a parameter OBJECT the
        // caller constructs, not a reference bound to the source.
        auto assign_param_by_value = [&](Function* op) -> TypePtr {
            if (!op || op->params.size() != 2 || !op->params[1]) {
                return nullptr;
            }
            TypePtr pt = op->params[1]->type;
            if (!pt || pt->kind != TypeKind::Struct || !pt->class_def) {
                return nullptr;
            }
            return pt;
        };
        // `always` = the target is a user-WRITTEN `= default`
        // declaration (#635). Such a function exists in the AST, so a
        // callsite pins it and MUST find a body; the memberwise
        // sequence below is that body even when no slot needs a real
        // call. For the implicitly-declared operator the opposite is
        // right: a call-free body means the class assigns bitwise, so
        // the caller discards the Function and the built-in Assign
        // path handles the site.
        //
        // #1403 — `owner_fn` is the Function this body belongs to: the
        // by-value argument arm mints a temporary, which has to live in
        // THAT function's locals (`mint_temp` files it with
        // `current_fn_`), and be destroyed at the end of the statement
        // that built it (the `SpanFrame`, #1050 B7).
        // #1158 (the ASSIGNMENT leg) — `&this->f[k0][k1]…` as an
        // lvalue, with the per-dimension subscript supplied by the
        // caller (`IntConst` for the unrolled form, a loop variable
        // read for the counted one). The mirror of the ctor arm's
        // `elem_addr` / `elem_addr_dyn`, one lambda instead of two
        // because only the index expression differs.
        auto array_elem_lvalue =
            [&](Variable* obj, std::size_t fidx, TypePtr ft,
                std::size_t ndims,
                const std::function<IrNodePtr(std::size_t)>& index_for)
            -> IrNodePtr {
            IrNodePtr cur = slot_lvalue(obj, c, fidx, ft, *anchor);
            for (std::size_t d = 0; d < ndims; ++d) {
                TypePtr cur_t = cur->type;
                TypePtr next_t =
                    (cur_t && cur_t->kind == TypeKind::Array)
                        ? cur_t->array.elem : nullptr;
                auto subs = make_node(IrKind::Subscript, *anchor);
                subs->type = next_t;
                subs->children.push_back(std::move(cur));
                subs->children.push_back(index_for(d));
                cur = std::move(subs);
            }
            return cur;
        };
        auto build_assign_body = [&](Function* owner_fn, bool is_move,
                                      Variable* this_v, Variable* other_v,
                                      bool always = false) -> IrNodePtr {
            auto body = make_node(IrKind::Block, *anchor);
            Function* saved_fn = current_fn_;
            current_fn_ = owner_fn;
            struct RestoreFn {
                Lowerer* lw; Function* saved;
                ~RestoreFn() { lw->current_fn_ = saved; }
            } restore_fn{this, saved_fn};
            bool any_call = always;
            // #1158 (the ASSIGNMENT leg) — [class.copy.assign]/12: "if
            // the subobject is an array, each element is assigned, in
            // the manner appropriate to the element type". The field
            // loop below asked only `ft->kind == Struct`, so an ARRAY
            // of class values fell through to the blanket bitwise
            // `Assign` and the element's `operator=` never ran: for
            // `struct W { Inner a[2]; }` with a counting `Inner::
            // operator=`, `w2 = w` copied the bits and called it ZERO
            // times (a deep-copying element — `std::string a[2]` — was
            // therefore aliased, the #977 shape). The ctor leg was
            // fixed by #1158 / #1161 in `array_member_calls`; this is
            // the same arm for assignment, with the same unroll bound
            // and the same counted-loop form above it.
            auto emit_array_assign = [&](IrNodePtr& out, std::size_t fidx,
                                         TypePtr ft) -> bool {
                std::vector<std::uint32_t> dims;
                TypePtr elem = ft;
                while (elem && elem->kind == TypeKind::Array) {
                    dims.push_back(elem->array.size);
                    elem = elem->array.elem;
                }
                if (dims.empty()) return false;
                if (!elem || elem->kind != TypeKind::Struct
                    || !elem->class_def) return false;
                std::size_t total = 1;
                for (std::uint32_t d : dims) {
                    if (d == 0) return false;     // `T a[0]` — nothing
                    total *= static_cast<std::size_t>(d);
                }
                Function* eop = find_own_assign(elem->class_def, is_move);
                if (!eop) return false;           // trivial: bits are right
                TypePtr elem_ptr = module_->types.pointer_to(elem);
                TypePtr by_val = assign_param_by_value(eop);
                // One element assignment, into `blk`, as its own
                // full-expression (#1403: a by-value `operator=(X)`
                // mints a temporary that dies with THIS statement).
                auto one = [&](IrNodePtr& blk,
                               const std::function<IrNodePtr(std::size_t)>&
                                   index_for) {
                    SpanFrame span(*this, *blk, *anchor);
                    auto addr_of = [&](Variable* obj) -> IrNodePtr {
                        auto ad = make_node(IrKind::UnaryOp, *anchor);
                        ad->un_op = UnOp::AddrOf;
                        ad->type = elem_ptr;
                        ad->children.push_back(array_elem_lvalue(
                            obj, fidx, ft, dims.size(), index_for));
                        return ad;
                    };
                    auto call = make_node(IrKind::Call, *anchor);
                    call->callee = eop;
                    call->type = eop->return_type;
                    call->children.push_back(addr_of(this_v));
                    if (by_val) {
                        // Same ownership funnel as the scalar arm —
                        // a bitwise image here is the #977 double free.
                        call->children.push_back(pass_arg(
                            array_elem_lvalue(other_v, fidx, ft,
                                              dims.size(), index_for),
                            by_val, *anchor,
                            is_move ? InitCategory::Rvalue
                                    : InitCategory::Lvalue));
                    } else {
                        call->children.push_back(addr_of(other_v));
                    }
                    auto stmt = make_node(IrKind::ExprStmt, *anchor);
                    stmt->children.push_back(std::move(call));
                    blk->children.push_back(std::move(stmt));
                };
                TypePtr idx_t = module_->types.int_t(::target::IntKind::Int);
                if (total <= kArrayMemberUnrollLimit) {
                    for (std::size_t f = 0; f < total; ++f) {
                        std::vector<std::size_t> ix(dims.size());
                        std::size_t rest = f;
                        for (std::size_t d = dims.size(); d > 0; --d) {
                            ix[d - 1] = rest % dims[d - 1];
                            rest /= dims[d - 1];
                        }
                        one(out, [&](std::size_t d) -> IrNodePtr {
                            auto k = make_node(IrKind::IntConst, *anchor);
                            k->int_value =
                                static_cast<std::int64_t>(ix[d]);
                            k->type = idx_t;
                            return k;
                        });
                    }
                    return true;
                }
                // #1161's counted-loop form: one `for` per dimension,
                // index locals owned by the function being built.
                if (!owner_fn) return false;
                std::vector<Variable*> idx;
                for (std::size_t d = 0; d < dims.size(); ++d) {
                    auto iv = std::make_unique<Variable>();
                    iv->name = st_.intern("__arr_i");
                    iv->type = idx_t;
                    iv->start_loc = c->start_loc;
                    iv->ast_back = anchor;
                    idx.push_back(iv.get());
                    owner_fn->locals.push_back(std::move(iv));
                }
                IrNodePtr inner = make_node(IrKind::Block, *anchor);
                one(inner, [&](std::size_t d) -> IrNodePtr {
                    auto kref = make_node(IrKind::VarRef, *anchor);
                    kref->var_ref = idx[d];
                    kref->type = idx_t;
                    auto rd = make_node(IrKind::LValueToRValue, *anchor);
                    rd->type = idx_t;
                    rd->children.push_back(std::move(kref));
                    return rd;
                });
                for (std::size_t d = dims.size(); d > 0; --d) {
                    const std::size_t di = d - 1;
                    auto decl = make_node(IrKind::VarDecl, *anchor);
                    decl->var_ref = idx[di];
                    auto zero = make_node(IrKind::IntConst, *anchor);
                    zero->int_value = 0;
                    zero->type = idx_t;
                    decl->children.push_back(std::move(zero));

                    auto kref = make_node(IrKind::VarRef, *anchor);
                    kref->var_ref = idx[di];
                    kref->type = idx_t;
                    auto rd = make_node(IrKind::LValueToRValue, *anchor);
                    rd->type = idx_t;
                    rd->children.push_back(std::move(kref));
                    auto lim = make_node(IrKind::IntConst, *anchor);
                    lim->int_value = static_cast<std::int64_t>(dims[di]);
                    lim->type = idx_t;
                    auto cond = make_node(IrKind::BinaryOp, *anchor);
                    cond->bin_op = BinOp::Lt;
                    cond->type = module_->types.bool_t();
                    cond->children.push_back(std::move(rd));
                    cond->children.push_back(std::move(lim));

                    auto sref = make_node(IrKind::VarRef, *anchor);
                    sref->var_ref = idx[di];
                    sref->type = idx_t;
                    auto step = make_node(IrKind::UnaryOp, *anchor);
                    step->un_op = UnOp::PreInc;
                    step->type = idx_t;
                    step->children.push_back(std::move(sref));

                    auto loop = make_node(IrKind::For, *anchor);
                    loop->children.push_back(std::move(decl));
                    loop->children.push_back(std::move(cond));
                    loop->children.push_back(std::move(step));
                    loop->children.push_back(std::move(inner));
                    inner = make_node(IrKind::Block, *anchor);
                    inner->children.push_back(std::move(loop));
                }
                out->children.push_back(std::move(inner));
                return true;
            };
            if (of_union && always) {
                IrNodePtr image = copy_image(this_v, other_v);
                image->children[0]->trivial_bitwise = is_move ? 2 : 1;
                body->children.push_back(std::move(image));
            }
            for (std::size_t i = 0; !of_union && i < c->fields.size(); ++i) {
                TypePtr ft = c->fields[i].type;
                if (!ft) continue;
                if (copy_union_slot(*body, this_v, other_v, c, i, is_move)) continue;
                Function* op = nullptr;
                if (ft->kind == TypeKind::Struct && ft->class_def) {
                    op = find_own_assign(ft->class_def, is_move);
                }
                if (!op && ft->kind == TypeKind::Array
                    && emit_array_assign(body, i, ft)) {
                    any_call = true;
                    continue;
                }
                if (op) {
                    // #1403 — one full-expression per subobject
                    // assignment ([intro.execution]/5): the by-value
                    // argument's temporary is destroyed at the end of
                    // THIS statement, so the frame is opened and
                    // closed around the one statement appended below.
                    SpanFrame span(*this, *body, *anchor);
                    auto call = make_node(IrKind::Call, *anchor);
                    call->callee = op;
                    call->type = op->return_type;
                    call->children.push_back(
                        slot_addr(this_v, c, i, ft, *anchor));
                    if (TypePtr pv = assign_param_by_value(op)) {
                        // A BY-VALUE `operator=(X)`: the parameter is
                        // an OBJECT of the caller's full-expression,
                        // copy-constructed (copy assignment) or
                        // move-constructed (move assignment) from the
                        // source subobject and passed by address for a
                        // class stamped `passed_by_address`
                        // (docs/design/by-value-param-ownership.md,
                        // D2'/D3). `pass_arg` is that funnel — a
                        // bitwise image here is the #977 double free.
                        // The synthesis has no argument AST, so the
                        // value category is stated instead of read
                        // (`InitCategory`, #1403).
                        call->children.push_back(pass_arg(
                            slot_lvalue(other_v, c, i, ft, *anchor), pv,
                            *anchor,
                            is_move ? InitCategory::Rvalue
                                    : InitCategory::Lvalue));
                    } else {
                        // The param is a Reference — pass the source
                        // slot's address, mirroring bind_ref's shape.
                        call->children.push_back(
                            slot_addr(other_v, c, i, ft, *anchor));
                    }
                    auto stmt = make_node(IrKind::ExprStmt, *anchor);
                    stmt->children.push_back(std::move(call));
                    body->children.push_back(std::move(stmt));
                    any_call = true;
                } else {
                    auto assign = make_node(IrKind::Assign, *anchor);
                    assign->type = ft;
                    assign->children.push_back(
                        slot_lvalue(this_v, c, i, ft, *anchor));
                    auto rd = make_node(IrKind::LValueToRValue, *anchor);
                    rd->type = ft;
                    rd->children.push_back(
                        slot_lvalue(other_v, c, i, ft, *anchor));
                    assign->children.push_back(std::move(rd));
                    // #1050 — a class subobject with no callable
                    // operator of its own: the bitwise store is its
                    // TRIVIAL assignment ([class.copy.assign]/12), the
                    // leg's `Trivial` verdict. A deleted one never gets
                    // here (the whole body is `mark_deleted` first).
                    if (ft->kind == TypeKind::Struct && ft->class_def) {
                        own_assign_trivial(*assign, ft->class_def,
                                           is_move ? AssignRhsCategory::Rvalue
                                                   : AssignRhsCategory::Lvalue);
                    } else if (ft->kind == TypeKind::Array) {
                        // #2070 — an ARRAY member `emit_array_assign`
                        // left to this store ([class.copy.assign]/12:
                        // each element assigned "in the manner
                        // appropriate to the element type"): it is an
                        // ASSIGNMENT too, so the interpreter writes the
                        // elements in place (`is_assignment_store`)
                        // and `int* p = &x.a[1]; x = y;` keeps `p`.
                        // Scalar elements use the built-in operator —
                        // trivial by definition; a class element gets
                        // the leg's own verdict. (The census reads
                        // the stamp only for a by-address CLASS LHS,
                        // so an array LHS counts exactly as before.)
                        TypePtr et = ft;
                        while (et && et->kind == TypeKind::Array)
                            et = et->array.elem;
                        if (et && et->kind == TypeKind::Struct
                            && et->class_def) {
                            own_assign_trivial(
                                *assign, et->class_def,
                                is_move ? AssignRhsCategory::Rvalue
                                        : AssignRhsCategory::Lvalue);
                        } else if (et) {
                            assign->trivial_bitwise = is_move ? 2 : 1;
                        }
                    }
                    auto stmt = make_node(IrKind::ExprStmt, *anchor);
                    stmt->children.push_back(std::move(assign));
                    body->children.push_back(std::move(stmt));
                }
            }
            if (!any_call) return nullptr;
            // `return *this;` — the method's `T&` result is the
            // `this` pointer's payload re-tagged as a Reference.
            auto ret = make_node(IrKind::Return, *anchor);
            auto rd = make_node(IrKind::LValueToRValue, *anchor);
            rd->type = module_->types.reference_to(
                module_->types.struct_of(c), RefKind::LValue);
            auto tref = make_node(IrKind::VarRef, *anchor);
            tref->var_ref = this_v;
            tref->type = this_v->type;
            rd->children.push_back(std::move(tref));
            ret->children.push_back(std::move(rd));
            body->children.push_back(std::move(ret));
            return body;
        };
        auto new_assign_fn = [&](bool other_is_rref) -> Function* {
            auto fn = std::make_unique<Function>();
            fn->name = st_.intern("operator=");
            // Both copy- and move-assignment return `C&`, never `C&&`
            // ([class.copy.assign]/1) — only the PARAMETER differs.
            fn->return_type = module_->types.reference_to(
                module_->types.struct_of(c), RefKind::LValue);
            fn->owning_class = c;
            fn->start_loc = c->start_loc;
            fn->ast_back = anchor;
            fn->implicitly_declared = true;   // #2075
            auto this_var = std::make_unique<Variable>();
            this_var->name = st_.intern("this");
            this_var->type = module_->types.pointer_to(
                module_->types.struct_of(c));
            this_var->start_loc = c->start_loc;
            this_var->ast_back = anchor;
            fn->params.push_back(std::move(this_var));
            auto ov = std::make_unique<Variable>();
            ov->name = st_.intern("__other");
            // Move-assign takes `C&&`, copy-assign `C&` — carried by
            // the type now, not by a Variable flag.
            ov->type = module_->types.reference_to(
                module_->types.struct_of(c),
                other_is_rref ? RefKind::RValue : RefKind::LValue);
            ov->start_loc = c->start_loc;
            fn->params.push_back(std::move(ov));
            Function* raw = fn.get();
            c->methods.push_back(raw);
            module_->functions.push_back(std::move(fn));
            return raw;
        };

        // Implicit copy assign is deleted by a user move ctor or
        // user move assign ([class.copy.assign]/7); implicit move
        // assign additionally by user copy ctor / copy assign /
        // dtor ([class.copy.assign]/8).
        if (fill_copy_assign) {
            if (!del_copy_assign.empty()) {
                mark_deleted(fill_copy_assign, del_copy_assign);  // #1337
            } else if (fillable(fill_copy_assign)) {
                fill_copy_assign->body = build_assign_body(
                    fill_copy_assign, false,
                    fill_copy_assign->params[0].get(),
                    fill_copy_assign->params[1].get(),
                    /*always=*/true);
            }
        } else if (!has_copy_assign && !has_move_assign && !has_move
                   && capturing_closure) {
            // /13 — deleted copy assignment. Declared (not omitted) so
            // `c1 = c2` picks it and is diagnosed; before #1147 the
            // memberwise body ran and the census counted its bitwise
            // seed (`AssignRhs bad`, the issue's own symptom).
            delete_special(new_assign_fn(false), NodeKind::FuncDecl,
                           "a closure type with captures has a deleted "
                           "copy assignment operator");
        } else if (!has_copy_assign && !has_move_assign && !has_move) {
            Function* fn = new_assign_fn(false);
            if (!del_copy_assign.empty()) {
                mark_deleted(fn, del_copy_assign);                // #1337
            } else {
                fn->body = build_assign_body(fn, false,
                                             fn->params[0].get(),
                                             fn->params[1].get(),
                                             has_assignment_template || dynamic);
                if (!fn->body) discard_last_fn();
            }
        }
        if (Function* const fn = rebuilt_move(true))
            fn->body = build_assign_body(fn, true, fn->params[0].get(), fn->params[1].get(), /*always=*/true);
        if (fill_move_assign) {
            if (!del_move_assign.empty()) {
                // [class.copy.assign]/9 — ignored by overload resolution.
                ignore_defaulted_deleted(fill_move_assign, del_move_assign);
            } else if (fillable(fill_move_assign)
                       && !wait_for_moving_templates(c, fill_move_assign, /*assign=*/true)) {
                fill_move_assign->body = build_assign_body(
                    fill_move_assign, true,
                    fill_move_assign->params[0].get(),
                    fill_move_assign->params[1].get(),
                    /*always=*/true);
            }
        } else if (capturing_closure) {
            // /13 declares only the deleted COPY assignment; a move
            // assignment is then not declared at all, so `c1 =
            // static_cast<C&&>(c2)` resolves to that deleted copy
            // operator. cpplet's operator= binding matches the
            // parameter's ref form first, so the `C&&` shape is spelled
            // out here — deleted too — rather than left to fall back on
            // the `C&` one. Once: this pass runs again for each class seen late.
            if (!has_move_assign)
                delete_special(new_assign_fn(true), NodeKind::FuncDecl,
                               "a closure type with captures has a deleted "
                               "copy assignment operator");
        } else if (!has_move_assign && !has_copy_assign
                   && !has_copy && !has_move && !has_own_dtor) {
            Function* fn = new_assign_fn(true);
            if (!del_move_assign.empty()) {
                // [class.copy.assign]/9 — see the move ctor arm: no
                // Function at all, an rvalue RHS assigns through the
                // copy assignment operator.
                discard_last_fn();
            } else if (!wait_for_moving_templates(c, fn, /*assign=*/true)) {
                // Beside a deleted copy assignment a trivial one is still what an rvalue selects.
                fn->body = build_assign_body(fn, true,
                                             fn->params[0].get(),
                                             fn->params[1].get(),
                                             has_assignment_template || dynamic || !del_copy_assign.empty());
                if (!fn->body) discard_last_fn();
            }
        }

        // ---- inherited constructors (`using Base::Base;`) ----------
        // [namespace.udecl]/3 + [class.inhctor.init]: a member
        // using-declaration naming a direct base class's constructor
        // makes each of that base's constructors a candidate for the
        // derived class. Model it the way the standard describes the
        // effect — one real derived ctor per candidate whose only job
        // is to forward its arguments to the base subobject; the
        // remaining bases and members are initialised exactly as the
        // implicit default ctor would.
        //
        // The base's default, copy and move ctors get no forwarder
        // ([over.match.funcs.general]/8) — the derived class's own
        // implicit ones already cover those shapes (`inherits_default`,
        // above, where it has none), and synthesizing
        // duplicates would make every `B b(other)` ambiguous.
        //
        // Runs last so the scans above (`has_any_ctor`, `has_copy`,
        // …) still see only the class's own members: an inherited
        // ctor suppresses neither the implicit default ctor nor the
        // implicit copy/move ones.
        const Node* class_body = nullptr;
        for (const auto& ch : anchor->children) {
            if (ch && ch->kind == NodeKind::ClassBody) {
                class_body = ch.get();
                break;
            }
        }
        if (!class_body) return;
        for (const auto& ch : class_body->children) {
            if (!ch || ch->kind != NodeKind::UsingDecl) continue;
            Class* base = inherited_ctor_base(c, *ch);
            if (!base) continue;
            if (base_slot_of(c, base) == SIZE_MAX) continue;
            // Snapshot: the loop appends to `c->methods`.
            std::vector<Function*> candidates(base->methods.begin(),
                                              base->methods.end());
            for (Function* bc : candidates) {
                if (!bc || bc->owning_class != base) continue;
                if (!bc->is_constructor) continue;
                if (!callable_select::ctor_has_runtime_body(bc)) continue;
                const std::size_t np = bc->params.size() >= 1
                                         ? bc->params.size() - 1 : 0;
                if (np == 0 && !callable_select::ctor_has_c_ellipsis(*bc))
                    continue;                       // default ctor
                if (np == 1 && bc->params[1]
                    && ctor_param_is_selfref(*bc->params[1], base)) {
                    continue;                       // copy / move ctor
                }
                // [over.match.funcs.general]/9: with a single parameter
                // the forwarder is only ever called with one argument,
                // and a first parameter `cv P&` / `cv P&&` with P
                // between the base and `c` (inclusive, [dcl.init.ref]/4)
                // excludes it from exactly that call — including an
                // instance of an inherited template, `template<class T>
                // B(const T&)` with T = c, which reaches this loop once
                // instantiated. `c`'s own copy / move constructor runs.
                if (np == 1 && bc->params[1]
                    && callable_select::inherited_ctor_excluded_for_one_argument(
                           base, c, bc->params[1]->type)) {
                    continue;
                }
                // A constructor of the class itself with the same
                // parameter types hides the inherited one
                // ([namespace.udecl]/14). Of two inherited ones the
                // better by [over.match.best]/2.7 stays, or the first
                // (`ambiguous_with`, below, says when no rule orders
                // them). Both stay where the parameters are proven to
                // differ (#3331: `A1(const int&)`, `A2(int&)`), and where
                // only the one that would go can be copy-initialised from.
                bool hidden = false;
                for (std::size_t mi = 0; mi < c->methods.size() && !hidden; ++mi) {
                    Function* m = c->methods[mi];
                    if (!m || m->owning_class != c) continue;
                    if (!m->is_constructor) continue;
                    const SameParams same =
                        same_ctor_parameters(*m, *bc, module_->target.info);
                    if (same == SameParams::No) continue;
                    if (same == SameParams::Yes && m->inherited_from) {
                        const InheritedOrder order = order_inherited_ctors(*c, *m, *bc);
                        if (order == InheritedOrder::Second
                            && (m->is_explicit || !bc->is_explicit)) {
                            c->methods.erase(c->methods.begin()
                                             + static_cast<std::ptrdiff_t>(mi--));
                            continue;
                        }
                        if (m->is_explicit != bc->is_explicit
                            && (order == InheritedOrder::Neither
                                || order == InheritedOrder::Second
                                || (order == InheritedOrder::First && m->is_explicit)))
                            continue;
                        // `A(const B&, int = 0)` and `B(const B&, int = 0)`:
                        // only the first is called with one argument.
                        if (callable_select::inherited_ctor_excluded_for_one_argument(*m, c)
                            != callable_select::inherited_ctor_excluded_for_one_argument(*bc, c))
                            continue;
                    }
                    hidden = true;
                }
                if (hidden) continue;

                auto fn = std::make_unique<Function>();
                fn->name = c->leaf;   // #1037
                fn->return_type = module_->types.void_t();
                fn->is_constructor = true;
                fn->inherited_from = bc;   // #2927
                fn->ambiguous_with = bc->ambiguous_with;   // `using D::D;`
                // #3124 — the candidate a using-declarator adds IS the
                // base constructor ([namespace.udecl]/16), so the
                // forwarder answers the pickers' two questions about
                // it as the base constructor does: `explicit` (every
                // copy-initialisation picker reads the forwarder's
                // flag — `D d = 5;` with an inherited `explicit
                // B(int)` ran it), and whether it is a template
                // specialisation (exact-match only, and a tie goes to
                // the non-template — a forwarder of `B(U&&)` [U = X]
                // that one initialisation materialised and refused
                // was the next one's concrete pick).
                fn->is_explicit = bc->is_explicit;
                fn->is_template_instance = bc->is_template_instance;
                fn->owning_class = c;
                fn->start_loc = c->start_loc;
                fn->ast_back = anchor;
                auto this_var = std::make_unique<Variable>();
                this_var->name = st_.intern("this");
                this_var->type = module_->types.pointer_to(
                    module_->types.struct_of(c));
                this_var->start_loc = c->start_loc;
                this_var->ast_back = anchor;
                fn->params.push_back(std::move(this_var));
                for (std::size_t i = 1; i < bc->params.size(); ++i) {
                    const Variable& sp = *bc->params[i];
                    auto pv = std::make_unique<Variable>();
                    pv->name = sp.name;
                    pv->type = sp.type;
                    pv->start_loc = c->start_loc;
                    // Point at the base ctor's ParamDecl so
                    // `ctor_param_score`'s AST fallback sees the same
                    // declaration the base ctor's own param has. The
                    // `T&` / `T&&` form needs no separate propagation:
                    // it rides along in `sp.type`, copied above.
                    pv->ast_back = sp.ast_back;
                    fn->params.push_back(std::move(pv));
                }
                Function* raw = fn.get();
                c->methods.push_back(raw);
                module_->functions.push_back(std::move(fn));
                Variable* md = add_most_derived(raw);

                const InheritedCall forward =
                    [&, raw, bc](std::size_t slot, Function* of_vbase) -> IrNodePtr {
                    Function* const target = of_vbase ? of_vbase : bc;
                    auto call = make_node(IrKind::Call, *anchor);
                    call->callee = target;
                    call->type = module_->types.void_t();
                    call->ctor_subobject_call = true;
                    call->children.push_back(
                        slot_addr(raw->params[0].get(), c, slot,
                                  module_->types.struct_of(target->owning_class),
                                  *anchor));
                    for (std::size_t i = 1; i < raw->params.size(); ++i) {
                        Variable* pv = raw->params[i].get();
                        auto ref = make_node(IrKind::VarRef, *anchor);
                        ref->var_ref = pv;
                        ref->type = pv->type;
                        if (pv->type
                            && pv->type->kind == TypeKind::Reference) {
                            call->children.push_back(bind_ref(
                                std::move(ref), pv->type, *anchor,
                                RefBind::Initialise,
                                /*a forwarded parameter: the same
                                  type*/ nullptr));
                        } else if (pv->type
                                   && pv->type->kind == TypeKind::Struct
                                   && pv->type->class_def
                                   && class_passed_by_address(
                                          pv->type->class_def)) {
                            // #3124 r2 — a by-value parameter of a class
                            // passed BY ADDRESS (D2'): the forwarder's
                            // slot holds the caller's parameter object,
                            // and the base constructor takes THAT object
                            // — [class.inhctor.init]/1 initialises the
                            // base "as if" by the inherited constructor
                            // itself, so the arguments are not copied
                            // again (g++ and clang run no copy
                            // constructor). Its address, as `pass_arg`
                            // hands one over; `to_rvalue` here was a
                            // bitwise image where an address belongs
                            // ("bound to a value that is no address").
                            call->children.push_back(bind_ref(
                                std::move(ref),
                                module_->types.reference_to(
                                    pv->type, RefKind::LValue),
                                *anchor, RefBind::Initialise,
                                /*a class object, never a bit-field*/
                                nullptr));
                        } else {
                            call->children.push_back(
                                to_rvalue(std::move(ref)));
                        }
                    }
                    auto stmt = make_node(IrKind::ExprStmt, *anchor);
                    stmt->children.push_back(std::move(call));
                    return stmt;
                };
                const std::vector<Function*> vbases = inherited_from_virtual_bases(*bc);
                raw->body = build_body(raw, 0, raw->params[0].get(),
                                       nullptr, md, base, &forward,
                                       /*keep_trivial=*/false, &vbases);
                if (raw->body) raw->synth_default_ctor_body = true;  // #787
            }
        }
        // #3334 — the inherited constructors whose selection is ambiguous. A
        // deleted constructor of a base counts, although it has no forwarder
        // ([dcl.fct.def.delete]/2). An `explicit` rival does not count
        // against a converting constructor: `D d = 1;` never sees it. Nor
        // does one that no call of its arity can select: a copy or move
        // constructor of `B` in `struct D : A, B` with `A(const B&)`.
        for (const auto& ch : class_body->children) {
            if (!ch || ch->kind != NodeKind::UsingDecl) continue;
            Class* base = inherited_ctor_base(c, *ch);
            if (!base || base_slot_of(c, base) == SIZE_MAX) continue;
            for (Function* m : c->methods) {
                if (!m || m->owning_class != c || !m->inherited_from
                    || m->inherited_from->owning_class == base)
                    continue;
                // A rival of every call goes before one of calls with more
                // than one argument.
                if (m->ambiguous_with
                    && !callable_select::inherited_ctor_excluded_for_one_argument(
                           *m->ambiguous_with, c))
                    continue;
                for (const Function* bc : base->methods) {
                    if (bc && bc->owning_class == base && bc->is_constructor
                        && (m->is_explicit || !bc->is_explicit)
                        && same_ctor_parameters(*m, *bc, module_->target.info)
                               == SameParams::Yes
                        && order_inherited_ctors(*c, *m, *bc)
                               == InheritedOrder::Neither) {
                        const bool excluded =
                            callable_select::inherited_ctor_excluded_for_one_argument(*bc, c);
                        if (excluded && (m->ambiguous_with || bc->params.size() == 2))
                            continue;
                        m->ambiguous_with = bc;
                        break;
                    }
                }
            }
        }
    };

    for (const auto& cls : module_->classes) {
        if (cls) ensure(cls.get());
    }
}

// #787 — decide, per class, who applies the default member
// initialisers: the constructor (correct — [class.base.init]/9 and
// /13.4) or the backend's eager storage build (the pre-#787 shape,
// which ran them before the base ctors and a second time on top of a
// mem-initializer).
//
// The flag may only be set when EVERY constructor a run can reach
// initialises them itself, because setting it is what makes the
// storage build stop:
//   - a user-written `CtorDef` — `build_ctor_mem_init_prologue` emits
//     an `IrKind::NsdmiInit` for every own member the mem-initializer
//     list omits;
//   - the memberwise default body `synthesize_implicit_constructors`
//     builds (including the `= default` fill and the inherited-ctor
//     forwarders) — same nodes, emitted unconditionally there because
//     this pass has not run yet;
//   - a copy/move ctor — its body opens with a whole-object assign
//     from the source, so no initializer is wanted at all.
// Anything else (a declared-only ctor with no body is not reachable;
// a class with NO constructor at all is created by the storage build
// alone) leaves the flag clear and the old behaviour in place.
//
// Runs after ctor synthesis and before body lowering, so the
// prologues in Phase C already see the final answer.
// #1012 — THE predicate: do the constructors of `c` construct the elements of
// its own member `i`, an array of class objects, one call each? Asked by the
// emitters (`emit_implicit_array_field_default` in the constructor prologue,
// `array_member_calls` in the memberwise bodies) and stamped on the class for
// the storage build, which leaves such a member alone and applies the element
// class's default member initializers to every other.
bool Lowerer::array_field_lowerable(Class* c, std::size_t i) {
    if (!c || i >= c->fields.size()) return false;
    if (i < c->field_origin.size() && c->field_origin[i] != c) return false;
    TypePtr elem = c->fields[i].type;
    if (!elem || elem->kind != TypeKind::Array) return false;
    std::size_t total = 1;
    while (elem && elem->kind == TypeKind::Array) {
        total *= static_cast<std::size_t>(elem->array.size);
        elem = elem->array.elem;
    }
    if (!elem || elem->kind != TypeKind::Struct || !elem->class_def) return false;
    if (total == 0) return false;
    return callable_select::ctor_has_runtime_body(
        pick_constructor(elem->class_def, std::vector<TypePtr>{}));
}

void Lowerer::stamp_array_fields_ctor_owned(Class* c) {
    c->array_field_ctor_owned.assign(c->fields.size(), false);
    for (std::size_t i = 0; i < c->fields.size(); ++i)
        c->array_field_ctor_owned[i] = !c->array_field_declined(i) && array_field_lowerable(c, i);
}

std::vector<Class*> Lowerer::template_default_subobjects(Class* c) {
    std::vector<Class*> out;
    if (!c) return out;
    auto consider = [&](Class* sub) {
        if (!sub || sub == c || !sub->ast_back) return;
        if (std::find(out.begin(), out.end(), sub) != out.end()) return;
        if (pick_constructor(sub, std::vector<TypePtr>{})) return;
        if (!callable_select::class_declares_ctor_template(sub)) return;
        out.push_back(sub);
    };
    for (Class* vb : c->virtual_subobjects) consider(vb);
    for (std::size_t bi = 0; bi < c->bases.size(); ++bi) {
        if (bi < c->base_is_virtual.size() && c->base_is_virtual[bi]) continue;
        consider(c->bases[bi]);
    }
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        if (i < c->field_origin.size() && c->field_origin[i] != c) continue;
        const Field& f = c->fields[i];
        if (f.constructed_by_owner || f.anon_anchor) continue;
        if (i < c->field_init_ast.size() && c->field_init_ast[i]) continue;
        TypePtr ft = f.type;
        while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
        if (ft && ft->kind == TypeKind::Struct) consider(ft->class_def);
    }
    return out;
}

// #2963 — contracts in lower_internal.h.
Lowerer::MovedByTemplate* Lowerer::moved_by_template(Class* sub, bool assign, bool is_const) {
    if (!sub || !sub->ast_back) return nullptr;
    const auto [at, fresh] = moved_by_template_.try_emplace({sub, assign, is_const});
    if (fresh) {
        const Scope* const scope = st_.scope_for(sub->ast_back);
        std::optional<MovingTemplate> chosen =
            semantics::moving_template(scope ? scope->owning_decl : nullptr, assign, is_const, st_);
        if (chosen && chosen->function->ast_node) at->second.chosen = std::move(chosen);
    }
    return at->second.chosen ? &at->second : nullptr;
}

bool Lowerer::is_moved_by_template(const Class* c, const Field& f) {
    TypePtr t = f.type;
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    if (!c->ast_back || !t || t->kind != TypeKind::Struct || t->class_def == c) return false;
    const MovedByTemplate* const m = moved_by_template(t->class_def, /*assign=*/false, f.is_const && !f.is_mutable);
    return m && !m->chosen->unusable_from(st_.scope_for(c->ast_back));
}

std::vector<std::pair<Class*, Lowerer::MovedByTemplate*>> Lowerer::moved_by_templates(Class* c, bool assign) {
    std::vector<std::pair<Class*, MovedByTemplate*>> out;
    for (const Field& f : c->fields) {
        TypePtr t = f.type;
        while (t && t->kind == TypeKind::Array) t = t->array.elem;
        if (!t || t->kind != TypeKind::Struct || t->class_def == c) continue;
        if (MovedByTemplate* m = moved_by_template(t->class_def, assign, f.is_const && !f.is_mutable))
            out.emplace_back(t->class_def, m);
    }
    return out;
}

bool Lowerer::wait_for_moving_templates(Class* c, Function* fn, bool assign) {
    for (const auto& [sub, moved] : moved_by_templates(c, assign)) {
        if (moved->function) continue;
        fn->body = make_node(IrKind::Block, *c->ast_back);
        pending_moves_.push_back({c, fn, assign});
        return true;
    }
    return false;
}

bool Lowerer::complete_pending_moves() {
    if (pending_moves_.empty()) return false;
    ReachWalker walk(*module_);
    seed_always_instantiated(walk);
    walk.run();
    std::vector<PendingMove> due, rest;
    for (const PendingMove& m : pending_moves_) (walk.reached(m.function) ? due : rest).push_back(m);
    pending_moves_ = std::move(rest);
    if (due.empty()) return false;
    for (const PendingMove& m : due) {
        for (const auto& [sub, moved] : moved_by_templates(m.cls, m.assign)) {
            if (moved->function) continue;
            // The member of the class body that declares the template.
            const Node* member = nullptr;
            for (const auto& part : sub->ast_back->children) {
                if (!part || part->kind != NodeKind::ClassBody) continue;
                for (const auto& d : part->children)
                    if (d && d->kind == NodeKind::TemplateDecl
                        && subtree_holds(*d, moved->chosen->function->ast_node, 0)) member = d.get();
            }
            const Scope* const scope = st_.scope_for(sub->ast_back);
            if (member)
                moved->function = instantiate_member_template_late(
                    *member, moved->chosen->mapping, moved->chosen->packs, sub,
                    scope ? scope->owning_decl : nullptr, *m.cls->ast_back);
        }
    }
    rebuild_moves_ = due;
    synthesize_implicit_constructors();
    rebuild_moves_.clear();
    for (const PendingMove& m : due)
        for (const auto& [sub, moved] : moved_by_templates(m.cls, m.assign))
            if (!moved->function)
                m.function->body = hard_placeholder(*m.cls->ast_back, "implicit move: the template of a member "
                                                                      "that overload resolution selects has no instance");
    return true;
}

bool Lowerer::complete_pending_default_ctors() {
    if (pending_default_ctors_.empty()) return false;
    ReachWalker walk(*module_);
    seed_always_instantiated(walk);
    walk.run();
    std::vector<std::pair<Class*, Function*>> due;
    for (auto it = pending_default_ctors_.begin();
         it != pending_default_ctors_.end();) {
        if (walk.reached(it->second)) {
            due.push_back(*it);
            it = pending_default_ctors_.erase(it);
        } else {
            ++it;
        }
    }
    if (due.empty()) return false;
    // The empty-pack specialisations first, every one of them: the
    // instantiation may mint a class and re-run the synthesis, which must
    // not meet a half-registered rebuild.
    for (const auto& [c, fn] : due) {
        for (Class* sub : template_default_subobjects(c)) {
            (void)default_ctor_or_template(sub, *c->ast_back);
        }
    }
    for (const auto& [c, fn] : due) {
        rebuild_default_ctors_[c] = fn;
        c->array_field_ctor_declined.clear();
    }
    synthesize_implicit_constructors();
    rebuild_default_ctors_.clear();
    // #1012 — the array arm of the rebuilt body now constructs the
    // elements, so the stamp says so — unless a constructor lowered
    // before this (a user one, or an inheriting one built with the
    // first synthesis) left them to the eager storage build.
    for (const auto& [c, fn] : due) {
        bool only_implicit = true;
        for (const Function* m : c->methods) {
            if (!m || m == fn || m->owning_class != c || !m->is_constructor) {
                continue;
            }
            if (!m->implicitly_declared || m->params.size() != 2) {
                only_implicit = false;
            }
        }
        if (only_implicit) {
            stamp_array_fields_ctor_owned(c);
        }
    }
    return true;
}

void Lowerer::mark_array_fields_ctor_owned() {
    for (const auto& cp : module_->classes) {
        Class* c = cp.get();
        if (!c) continue;
        // Unions keep the bitwise/eager model wholesale, exactly as
        // `mark_nsdmi_ctor_owned` does.
        if (c->ast_back && c->ast_back->keyword_id == KeywordId::Union) {
            continue;
        }
        stamp_array_fields_ctor_owned(c);
    }
}

void Lowerer::mark_nsdmi_ctor_owned() {
    for (const auto& cp : module_->classes) {
        Class* c = cp.get();
        if (!c) continue;
        // #3173 — `member_ctor_owns_nsdmi` (ir.h): a default constructor,
        // or a non-copy, non-move, non-inherited one, that will have a
        // body at run time. Read through `ctor_has_runtime_body`, because
        // a user constructor's body is still pending here.
        c->member_nsdmi_ctor_owned = false;
        for (const Function* m : c->methods) {
            if (!m || !m->is_constructor || m->owning_class != c
                || !callable_select::ctor_has_runtime_body(m))
                continue;
            if (m->inherited_from) continue;
            if (m->params.size() == 1) { c->member_nsdmi_ctor_owned = true; break; }
            if (ctor_may_copy_or_move(*m, c)) continue;   // a copy or move constructor
            c->member_nsdmi_ctor_owned = true;
            break;
        }
        // A constructor template counts as such a constructor: its
        // instances are never copy or move constructors, and they join
        // `methods` only when body lowering first selects one, after this
        // pass. `struct TT { T x = T(3); template<class... A> TT(A...) {} };`
        // as a member built `x` in the storage build and again in
        // `TT<>()`'s prologue.
        const bool ctor_template = callable_select::class_declares_ctor_template(c);
        if (!c->member_nsdmi_ctor_owned && ctor_template) c->member_nsdmi_ctor_owned = true;
        c->needs_initializer = !ctor_template
            && c->aggregate_verdict > static_cast<signed char>(semantics::AggregateVerdict::Aggregate)
            && !pick_constructor(c, std::vector<TypePtr>{});
        // Unions keep the bitwise/eager model wholesale (the
        // synthesis pass skips them too).
        if (c->ast_back && c->ast_back->keyword_id == KeywordId::Union) {
            continue;
        }
        bool any_own_init = false;
        for (std::size_t i = 0; i < c->fields.size()
                                && i < c->field_init_ast.size(); ++i) {
            if (i < c->field_origin.size() && c->field_origin[i] != c) {
                continue;
            }
            if (c->field_init_ast[i]) { any_own_init = true; break; }
        }
        if (!any_own_init) continue;
        bool any_reachable = false;
        bool all_apply = true;
        for (Function* m : c->methods) {
            if (!m || m->owning_class != c || !m->is_constructor) continue;
            if (!callable_select::ctor_has_runtime_body(m)) continue;
            any_reachable = true;
            const bool user_def = m->ast_back
                && m->ast_back->kind == NodeKind::CtorDef
                && !m->ast_back->is_defaulted;
            const bool copy_move = ctor_may_copy_or_move(*m, c);
            if (!user_def && !copy_move && !m->synth_default_ctor_body) {
                all_apply = false;
                break;
            }
        }
        c->nsdmi_ctor_owned = any_reachable && all_apply;
    }
}

// #680 — does `n` read `v` anywhere in its subtree? Used to decide
// whether a class's synthesized member-init receiver was actually
// needed; only then does `Class::field_init_this` get published, so
// a backend pays for the object-under-construction binding only
// where one of these expressions can observe it.
bool ir_uses_var(const IrNode& n, const Variable* v) {
    if (n.var_ref == v) return true;
    for (const auto& c : n.children) {
        if (c && ir_uses_var(*c, v)) return true;
    }
    return false;
}

namespace {
// The block a constructor's own statements stand in: its body, or the body of
// its function-try-block.
IrNode& constructor_statements(Function& f) {
    IrNode* b = f.body.get();
    if (b->children.size() == 1 && b->children[0] && b->children[0]->kind == IrKind::Try
        && !b->children[0]->children.empty() && b->children[0]->children[0]
        && b->children[0]->children[0]->kind == IrKind::Block)
        b = b->children[0]->children[0].get();
    return *b;
}
}  // namespace

// [class.temporary]/6: what the default member initializer of an aggregate
// member binds to a reference, and the array of a list in it, live until the
// constructor exits. The initializer is lowered in each constructor that
// applies it, in place of its `NsdmiInit`: the temporaries are locals of the
// constructor then. True when it lowered any.
bool Lowerer::lower_extending_initializers() {
    if (extending_initializers_.empty()) return false;
    bool any = false;
    for (std::size_t k = 0; k < module_->functions.size(); ++k) {
        Function* f = module_->functions[k].get();
        if (!f || !f->is_constructor || !f->body || f->body->kind != IrKind::Block || f->params.empty()
            || !extended_constructors_.insert(f).second)
            continue;
        Variable* self = f->params.front().get();
        std::vector<IrNodePtr*> found;
        const auto walk = [&](auto&& again, IrNodePtr& n) -> void {
            if (!n) return;
            if (n->kind == IrKind::NsdmiInit && n->var_ref == self
                && extending_initializers_.count({n->class_ref, n->field_index}) != 0
                && n->class_ref->nsdmi_ctor_owned)
                found.push_back(&n);
            for (auto& c : n->children) again(again, c);
        };
        walk(walk, f->body);
        for (IrNodePtr* at : found) {
            any = true;
            Class* c = (*at)->class_ref;
            const std::size_t slot = (*at)->field_index;
            const Node& src = *c->field_init_ast[slot];
            Scope* saved_scope = current_scope_;
            Function* saved_fn = current_fn_;
            Class* saved_cls = current_class_;
            Variable* saved_this = this_var_;
            current_fn_ = f;
            current_class_ = c;
            this_var_ = self;
            current_scope_ = c->ast_back ? st_.scope_for(c->ast_back) : nullptr;
            {
                UnitScope unit(*this, UnitKey::nsdmi(c, static_cast<int>(slot)), /*edge=*/true);
                FullExprFrame frame(*this, FrameKind::FullExpr);
                IrNodePtr value = default_member_initializer_value(c, slot, src);
                auto object = make_node(IrKind::UnaryOp, src);
                object->un_op = UnOp::Deref;
                object->type = module_->types.struct_of(c);
                auto ref = make_node(IrKind::VarRef, src);
                ref->var_ref = self;
                ref->type = self->type;
                object->children.push_back(to_rvalue(std::move(ref)));
                auto member = make_node(IrKind::FieldAccess, src);
                member->class_ref = c;
                member->field_index = static_cast<std::uint32_t>(slot);
                member->type = c->fields[slot].type;
                member->children.push_back(std::move(object));
                const std::vector<Variable*> bound = extend_aggregate_init_reference_temps(*value);
                auto assign = make_node(IrKind::Assign, src);
                assign->type = member->type;
                assign->children.push_back(std::move(member));
                assign->children.push_back(std::move(value));
                IrNodePtr stmt = make_node(IrKind::ExprStmt, src);
                stmt->children.push_back(std::move(assign));
                std::vector<Variable*> kept;
                for (auto it = block_locals_.back().rbegin(); it != block_locals_.back().rend(); ++it)
                    if (std::find(bound.begin(), bound.end(), *it) != bound.end()) kept.push_back(*it);
                IrNode* roots[1] = {stmt.get()};
                std::vector<IrNodePtr> ends = emit_frame_temp_dtors(kept, roots, roots + 1, src);
                stmt = frame.close_around(std::move(stmt), src);
                stmt->ctor_inits_slot = (*at)->ctor_inits_slot;
                *at = std::move(stmt);
                if (!ends.empty()) constructor_exits_[f].push_back({at->get(), std::move(ends)});
            }
            current_scope_ = saved_scope;
            current_fn_ = saved_fn;
            current_class_ = saved_cls;
            this_var_ = saved_this;
        }
    }
    return any;
}

// Is `stmt` the one store that builds member `slot` of `*this` as a whole?
static bool stores_whole_member(const IrNode& stmt, const Class* cls, std::size_t slot) {
    if (stmt.kind == IrKind::Block)
        return std::any_of(stmt.children.begin(), stmt.children.end(), [&](const IrNodePtr& c) {
            return c && stores_whole_member(*c, cls, slot);
        });
    if (stmt.kind != IrKind::ExprStmt || stmt.children.empty() || !stmt.children[0]
        || stmt.children[0]->kind != IrKind::Assign || stmt.children[0]->children.empty())
        return false;
    const IrNode* to = stmt.children[0]->children[0].get();
    return to && to->kind == IrKind::FieldAccess && to->class_ref == cls && to->field_index == slot;
}

// The end of the temporaries that the initialisers in statements [from, to) of
// a constructor extended, the last initialiser's first.
std::vector<IrNodePtr> Lowerer::take_constructor_exit(Function& f, const std::vector<IrNodePtr>& stmts,
                                                      std::size_t from, std::size_t to) {
    std::vector<IrNodePtr> out;
    const auto it = constructor_exits_.find(&f);
    if (it == constructor_exits_.end()) return out;
    const auto within = [](auto&& self, const IrNode& n, const IrNode* want) -> bool {
        if (&n == want) return true;
        return std::any_of(n.children.begin(), n.children.end(),
                           [&](const IrNodePtr& c) { return c && self(self, *c, want); });
    };
    for (std::size_t j = std::min(to, stmts.size()); j-- > from;)
        for (auto e = it->second.rbegin(); e != it->second.rend(); ++e) {
            if (!stmts[j] || e->ends.empty() || !within(within, *stmts[j], e->init)) continue;
            out.insert(out.end(), std::make_move_iterator(e->ends.begin()), std::make_move_iterator(e->ends.end()));
            e->ends.clear();
        }
    return out;
}

// A constructor that has no ladder (`wrap_ctors_for_subobject_unwind` places
// them between the members): no member of it is destroyed when it throws.
void Lowerer::end_temporaries_at_constructor_exit() {
    for (auto& entry : constructor_exits_) {
        IrNode& at = constructor_statements(*entry.first);
        std::vector<IrNodePtr> ends = take_constructor_exit(*entry.first, at.children, 0, at.children.size());
        if (ends.empty()) continue;
        auto inner = make_node(IrKind::Block, *entry.first->owning_class->ast_back);
        inner->children = std::move(at.children);
        inner->cleanup = std::move(at.cleanup);
        at.children.clear();
        at.children.push_back(std::move(inner));
        at.cleanup = std::move(ends);
    }
    constructor_exits_.clear();
}

// The value of the default member initializer `ast` of member `i` of `cls`,
// lowered where the caller stands: `current_scope_`, `this_var_` and the frame
// its temporaries join are the caller's.
IrNodePtr Lowerer::default_member_initializer_value(Class* cls, std::size_t i, const Node& ast) {
    IrNodePtr ir;
    // Class-typed multi-element brace-init for a member —
    // `struct C { Point p = {7, 13}; };`. The AST init is
    // an InitList against the field's class type; build an
    // `IrKind::Construct` so the interp materialises a
    // ValueList shape directly (the field's slot in
    // `default_value`'s ValueList walks into the Construct
    // op).
    TypePtr field_t = cls->fields[i].type;
    // #1205 — the SEVENTH route into the one
    // [dcl.init.string] leg: a default member initializer on
    // a character array (`struct N { char d[4] = "abc"; };`).
    // The generic lowering below stored the `StringConst`
    // POINTER into the array slot the interpreter fills from
    // `field_init_ir`, so `N n{}; n.d[1]` trapped ("Subscript
    // base isn't an array value"). Value form, like the
    // namespace-scope route.
    if (const Node* nsdmi_str =
            string_lit_for_array_init(ast, field_t)) {
        ir = build_string_lit_array_value(*nsdmi_str, field_t);
    }
    Class* field_cls = (field_t && field_t->kind == TypeKind::Struct)
                          ? field_t->class_def : nullptr;
    // #1243 — [over.match.list]/1 phase 1 for a DEFAULT MEMBER
    // INITIALIZER spelled with a brace list.
    // (`std::vector<int> v_{7};`,
    // `std::vector<const D*> reg_ = {nullptr};`). The
    // local-variable route (lower_call.cpp's four #853 sites)
    // and the namespace-scope route (#929, `lower_global_
    // initializers`) both give an `initializer_list` ctor first
    // refusal; this route had NO phase 1 at all, so the brace
    // list was handed on as a POSITIONAL argument list and the
    // arity-matched ctor won — `v_{7}` ran `vector(size_type)`
    // (a silent seven-element vector), `reg_{nullptr}` ran a
    // ctor whose argument is a raw pointer image and left a
    // NON-struct value in the member slot, which trapped in
    // `~vector` (the `scopes` rung's mechanism 8, symbol_
    // table.h:188). Same selector, same builders as the two
    // routes that were right: `select_il_ctor` (#860/#932 owns
    // the spelling gate, the ctor shape and the element
    // viability) then a builder.
    //
    // #1251 — the BUILDER is the block-scope one
    // (`build_il_ctor_construct_expr` -> the #853 sites'
    // `build_il_call_arg_block`), NOT `build_global_il_ctor_
    // construct`. An NSDMI is not a namespace-scope object:
    // this IR is re-evaluated for EVERY object, in a fresh env
    // with the receiver bound (`Class::field_init_this`), so
    // the backing array belongs INSIDE the expression. As a
    // hidden module-static global it was evaluated once at
    // global-init time and receiver-blind: `v_{a_, 2}` (an
    // element naming a sibling member) trapped "use of unbound
    // variable" on `__minit_this_`, and `v_{f()}` called `f`
    // ONCE for every object of the class. The global builder
    // stays for namespace-scope objects only.
    //
    // Moving the BUILDER is only half of it: the SELECTOR used
    // to refuse phase 1 outright when there is no enclosing
    // `current_fn_` unless the caller passed `at_global_scope`,
    // so borrowing the block-scope builder here handed the
    // nested-element route (`emit_il_backing_elem` ->
    // `list_init_needs_call` / `emit_member_ctor_call`) a "no
    // il ctor" answer and `v_{{1, 2}, {3}}`'s inner list became
    // `vector<int>(1, 2)`. That flag is retired: phase 1 is a
    // question about the LIST and the CLASS, never about where
    // the lowering stands (`select_il_ctor`, lower_internal.h).
    // The array ends with the initializer here; the object of a
    // list lives with its own (`lower_omitted_elements_in_place`).
    // In a class with constructors it lives until the constructor exits
    // (`lower_extending_initializers`).
    if (!ir && cls->is_aggregate()) ir = lower_list_element(ast, field_t);
    if (field_cls && ast.kind == NodeKind::InitList && ast.children.empty()
        && empty_list_builds_elements(field_cls))
        ir = build_omitted_element(field_t, ast);
    if (!ir && field_cls && ast.kind == NodeKind::InitList) {
        bool designated = false;
        for (const auto& c : ast.children) {
            if (c && c->kind == NodeKind::DesignatedInit) {
                designated = true;
                break;
            }
        }
        Class* il_cls = nullptr;
        Function* il_ctor =
            designated ? nullptr
                       : select_il_ctor(field_cls, ast,
                                        /*arg_types=*/nullptr,
                                        il_cls);
        if (il_ctor && il_cls && il_ctor->body) {
            ir = build_il_ctor_construct_expr(field_t, ast,
                                              il_ctor, il_cls);
        }
        // #1251 — NOT extended to a member whose OWN type is
        // `std::initializer_list<E>` (`struct M {
        // std::initializer_list<int> il_{1, 2, 3}; };`). The
        // block-scope builder can build it, but the program is
        // ILL-FORMED: [dcl.init.list]/6 gives the backing array
        // the lifetime of the mem-initializer's full-expression,
        // so the member dangles from the moment the constructor
        // finishes, and clang and gcc both reject it ("backing
        // array … is a temporary object whose lifetime would be
        // shorter than the lifetime of the constructed object").
        // Building it would trade today's loud refusal (the
        // aggregate leg's Placeholder, since `initializer_list`
        // has user-declared constructors) for a silent dangling
        // member. The refusal stays.
    }
    // #1271 — half (a): [dcl.init.list]/3 for a DEFAULT MEMBER
    // INITIALIZER spelled `U m_{3, 4}`. This leg is the
    // AGGREGATE one (positional member-wise write), and it ran
    // BEFORE anyone asked whether `field_cls` is an aggregate at
    // all: a class with user-declared constructors is not
    // ([dcl.init.aggr]/1 leg 1), and a brace list on it is
    // constructor overload resolution. The only rescue inside
    // the aggregate builder was #882's `sole_ctor_for_arity`,
    // which re-forces a call only when EXACTLY ONE declared ctor
    // fits the arity — two arity-2 ctors (`U(int, int)` /
    // `U(double, double)`) defeated it and the elements were
    // written into the fields positionally (`{3, 4}` instead of
    // `U(3, 4)`'s `{30, 4}`). Declining here hands the list to
    // the phase-2 leg below (`build_global_ctor_construct` ->
    // `select_init_ctor`, the SAME selector the local-variable
    // route runs), which ranks the candidates by conversion.
    // Phase 1 (the `initializer_list` ctor) already ran above.
    // `{{…}}` of an aggregate: the inner list is for its first element.
    if (!ir && field_cls
        && ast.kind == NodeKind::InitList
        && (ast.children.size() >= 2 || list_is_aggregate_elements(field_cls, ast))
        && !class_has_declared_ctor(field_cls)) {
        ir = lower_class_construct(ast, field_cls, field_t);
    }
    // #680 — a class-typed member whose default initializer
    // needs a real CONSTRUCTOR CALL: `struct C { R a{1}; };`
    // with `R(int)`. The aggregate path above can't express
    // it (and never fires for a single-element list), and
    // the generic fallback lowered `{1}` to the bare `1`,
    // leaving an int in a struct-shaped slot — the interp
    // then tripped "FieldAccess parent is not a struct
    // value" on the first member read. Same `Construct`
    // shape a namespace-scope `R g{1};` gets.
    if (!ir && field_cls
        && (ast.kind == NodeKind::InitList
            || ast.kind == NodeKind::ParenExpr)) {
        std::vector<const Node*> args;
        for (const auto& a : ast.children) {
            if (a) args.push_back(a.get());
        }
        // (What it lowered is dropped when no constructor takes it.)
        FullExprFrame tried(*this, FrameKind::Speculative);
        ir = build_global_ctor_construct(ast, field_t, args);
        if (ir) tried.commit();
        else tried.drop();
    }
    // #1092 — the COPY-init NSDMI `struct H { V m = 5; };`.
    // Only the braced and parenthesised forms above reached
    // the ctor route, so this shape fell through to the
    // generic `lower_expr` below and stored the bare `5` in a
    // class-shaped slot — the same wrong-shape trap #680 fixed
    // for `R a{1}`, just one initialiser form later. The whole
    // initialiser is ONE argument here, and `ConvInit::Copy`
    // keeps `explicit` ctors out of the candidate set
    // ([over.match.copy]/1).
    if (!ir && field_cls
        && ast.kind != NodeKind::InitList
        && ast.kind != NodeKind::ParenExpr
        && ast.kind != NodeKind::ParenGroup) {
        std::vector<const Node*> args{&ast};
        ir = build_global_ctor_construct(ast, field_t, args,
                                         ConvInit::Copy);
    }
    // …and when no ctor claims it, a ONE-element brace list
    // for a class-typed member is still aggregate init:
    // `struct P { int x; }; struct C { P p = {7}; };`. The
    // `>= 2` branch above deliberately leaves the single
    // element to the ctor probe (that is where `R a{1}`
    // belongs); once that has passed, falling through to the
    // generic `lower_expr` would store the bare `7` in a
    // struct-shaped slot — the same wrong-shape trap.
    if (!ir && field_cls && ast.kind == NodeKind::InitList) {
        ir = lower_class_construct(ast, field_cls, field_t);
    }
    // CB-122: array-typed field with multi-element InitList
    // default — `struct S { int arr[3] = {10, 20, 30}; };`.
    // Build an `IrKind::Construct` whose `class_ref` is null
    // and `type` is the array type; the interpreter's
    // Construct case materialises the ValueList directly
    // (mirrors the namespace-scope `constexpr int arr[3] =
    // {1, 2, 3};` shape). Without this the field's
    // default-init lowering falls through to
    // `lower_expr(InitList)` which trips the multi-element
    // brace-init placeholder.
    // #2300 T7e stage 4 — a REFERENCE member's default member
    // initializer binds the reference ([dcl.init.ref]: a glvalue
    // of another IR type binds a converted temporary, one of the
    // same type the object), exactly as the mem-init route does;
    // the member's spelled type feeds only the bit-field refusal
    // (`spelled_field_type`). The value
    // route below stored the referent's VALUE into the
    // reference slot, which the first read then followed as an
    // address.
    if (!ir && field_t && field_t->kind == TypeKind::Reference) {
        ir = bind_reference_member(ast, field_t, spelled_field_type(cls, i));
    }
    if (!ir
        && field_t
        && field_t->kind == TypeKind::Array
        && ast.kind == NodeKind::InitList) {
        // #2719 — the namespace-scope array's value builder
        // (`build_array_value`, lower_stmt.cpp): a nested
        // braced list is lowered against the ELEMENT type — a
        // sub-array's own clauses (`int d[2][2] = {{1, 2}, {3,
        // 4}};`), a class element's aggregate or constructor
        // initialisation (`P d[2] = {{1, 2}, {3, 4}};`) — with
        // brace elision into a sub-array ([dcl.init.aggr]/16),
        // every clause through the #924/#1046 ownership and
        // conversion funnel (#1834 #1862 arithmetic included),
        // and an unreached class element value-initialised by
        // its default constructor ([dcl.init.aggr]/5). This
        // leg used to lower each clause with no target type,
        // so a nested list became the "multi-element
        // brace-init" Placeholder that trapped when the object
        // was built.
        std::size_t clause_pos = 0;
        ir = build_array_value(ast, clause_pos, field_t, ast);
    }
    if (!ir) {
        // #1834 #1862 — `float m = 0.1;` / `double d = 3;` /
        // `bool b{7};` as an NSDMI: the member's implicit
        // arithmetic conversion.
        // (`P b = A{1};` with `A::operator P()`: first, as at a
        // declared object.)
        IrNodePtr e = convert_class_to_class(lower_expr(ast), field_t, ast);
        if (e && field_cls && xvalue_of_temporary(*e))
            e = own_aggregate_element(std::move(e), field_t, ast);
        e = to_rvalue(std::move(e));
        // #1914 — a CLASS operand at a SCALAR member (`long m =
        // S{};` with `operator T()`, `int f = Conv{8};`): the
        // conversion function runs, as on every other scalar
        // destination (#2159 / #2160). The value was stored RAW
        // (silently wrong; reachable through `= T{…}` since the
        // class-body brace-init folds, #1677). When no
        // conversion applies, the class value never reaches the
        // scalar slot — a HARD refusal instead.
        auto is_class_t = [](const TypePtr& t) {
            if (!t) return false;
            const TypePtr& u = (t->kind == TypeKind::Reference)
                                   ? t->pointee : t;
            return u && u->kind == TypeKind::Struct;
        };
        if (e && e->kind != IrKind::Placeholder && field_t
            && field_t->kind != TypeKind::Struct
            && field_t->kind != TypeKind::Array
            && is_class_t(e->type)) {
            e = apply_user_conversion(
                std::move(e), field_t, ast,
                ast.kind == NodeKind::InitList ? ConvInit::Direct
                                                : ConvInit::Copy,
                &ast);
            if (e && is_class_t(e->type)) {
                e = hard_placeholder(ast,
                    "default member initialiser: no conversion "
                    "from a class operand to a scalar member");
            }
        }
        ir = promote_integral_if_needed(field_t, std::move(e), ast);
    }
    return ir;
}

// Lower the AST nodes captured at flatten time for each Field's
// default member initializer (`int x = 5;` / `int z{42};`) into
// standalone IR. Runs after function bodies so the existing
// `lower_expr` machinery has all the type / scope state it needs.
// The interpreter consults `Class::field_init_ir` when default-
// constructing a Value of class type — see
// `Interpreter::default_value` in tree_interp.cpp.
void Lowerer::lower_member_initializers() {
    // #1243 — hidden `initializer_list` backing arrays minted by the
    // phase-1 leg below, buffered exactly as `lower_global_initializers`
    // buffers its own: the builders are shared with that pass and take
    // the pending list by reference. Flushed into `module_->globals`
    // after the loop.
    std::vector<std::unique_ptr<GlobalVar>> pending_il_globals;
    for (const auto& cls : module_->classes) {
        if (!cls || (reached_only_ && !reached_only_->live(cls.get()))) continue;
        // #704 — resize (never assign): the pass can run more than
        // once, and entries lowered by an earlier run are skipped
        // below, so their flags must survive.
        cls->field_init_sibling.resize(cls->fields.size(), false);
        // The receiver every own initializer of this class lowers
        // its implicit member accesses against. Created up front (a
        // `Variable` with no storage cost until an initializer
        // actually references it) and dropped again below when none
        // did.
        Variable* self = nullptr;
        bool has_own_init = false;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (!cls->field_init_ast[i]) continue;
            if (i < cls->field_origin.size()
                && cls->field_origin[i] != cls.get()) continue;
            has_own_init = true;
            break;
        }
        if (has_own_init && cls->ast_back) {
            // A synthetic RECEIVER for the class's own member
            // initializers, not an object (#1050 B8). The slot's
            // `start_loc` is the CLASS's, which is not the anchor
            // node's, so it is restamped after the mint.
            self = mint_temp(
                module_->types.pointer_to(module_->types.struct_of(cls.get())),
                *cls->ast_back, SlotPolicy::ModuleStatic,
                TempSpec{"__minit_this_", /*numbered=*/true,
                         /*is_temp=*/false});
            if (self) self->start_loc = cls->start_loc;
        }
        // The init expression lives in the source class's scope.
        // For an inherited slot (origin != cls), the AST init
        // pointer comes from the base; lower against THAT class's
        // own scope so name lookup resolves correctly.
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            const Node* ast = cls->field_init_ast[i];
            if (!ast) continue;
            if (cls->field_init_ir[i]) continue;     // already lowered
            Class* origin = cls->field_origin[i];
            Scope* saved = current_scope_;
            current_scope_ = (origin && origin->ast_back)
                                 ? st_.scope_for(origin->ast_back)
                                 : nullptr;
            Function* saved_fn = current_fn_;
            Class* saved_cls = current_class_;
            Variable* saved_this = this_var_;
            // docs/design/on-use-units.md — this code IS the NSDMI unit:
            // the declaring class's own slot (an inherited slot is the
            // base's member initializer, lowered again here).
            Class* unit_cls = origin ? origin : cls.get();
            int unit_slot = static_cast<int>(i);
            if (unit_cls != cls.get()) {
                unit_slot = -1;
                for (std::size_t j = 0; j < unit_cls->field_init_ast.size(); ++j) {
                    if (unit_cls->field_init_ast[j] == ast) {
                        unit_slot = static_cast<int>(j);
                        break;
                    }
                }
            }
            UnitScope nsdmi_unit(*this, unit_slot >= 0
                                            ? UnitKey::nsdmi(unit_cls, unit_slot)
                                            : UnitKey::nsdmi(cls.get(), static_cast<int>(i)),
                                 /*edge=*/false);
            current_fn_ = nullptr;
            current_class_ = origin;
            // #680 — an own initializer may name a sibling member
            // (`int b = a * 2;`); bind the synthesized receiver so
            // the NameRef path lowers it as `this->a` instead of
            // Placeholdering. An INHERITED slot's IR is never the
            // one a backend evaluates (the base's own entry is),
            // so it keeps the receiver-less lowering.
            this_var_ = (origin == cls.get()) ? self : nullptr;
            // [class.temporary]/4 — the default member initializer is a
            // full-expression ([intro.execution]/5.4): `B b = mk(6);`
            // with `D mk(int)` destroys its `D` temporary once `b` is
            // built. Same RAII frame as `lower_global_initializers`'s;
            // the temporaries become `Class::field_init_cleanup[i]`.
            struct NsdmiInitFrame {
                Lowerer& lw;
                Class* c;
                std::size_t slot;
                const Node& src;
                bool saved_flag;
                FullExprFrame frame;
                NsdmiInitFrame(Lowerer& l, Class* cl, std::size_t i, const Node& s)
                    : lw(l), c(cl), slot(i), src(s), saved_flag(l.ginit_full_expr_),
                      frame(l, FrameKind::FullExpr) {
                    lw.ginit_full_expr_ = true;
                }
                NsdmiInitFrame(const NsdmiInitFrame&) = delete;
                NsdmiInitFrame& operator=(const NsdmiInitFrame&) = delete;
                ~NsdmiInitFrame() {
                    lw.ginit_full_expr_ = saved_flag;
                    // [class.temporary]/6 — an aggregate member's reference
                    // member (`RA ra{S(4), 1};`) binds its temporary until
                    // the CONSTRUCTOR exits (g++ -Wextra: "only persists
                    // until the constructor exits"), so it outlives this
                    // full-expression: kept out of the cleanup, never
                    // destroyed early. NOT given static storage, unlike a
                    // global's: one static slot would be shared by every
                    // object of the class, and a construction nested in
                    // the constructor (recursion, reentrancy) would
                    // overwrite the outer object's referent SILENTLY. The
                    // constructors of the class lower such an initializer
                    // again (`lower_extending_initializers`), with locals of
                    // their own; here its storage is the evaluation's, so
                    // reading it after the initializer traps loudly.
                    if (slot < c->field_init_ir.size() && c->field_init_ir[slot]
                        && c->field_init_ir[slot]->kind != IrKind::Placeholder) {
                        // One bound by the default member initializer of an
                        // element the list leaves out ends here: no
                        // constructor's exit follows.
                        const Variable* lost = nullptr;
                        const std::vector<Variable*> bound = extend_aggregate_init_reference_temps(*c->field_init_ir[slot]);
                        if (!bound.empty()) lw.extending_initializers_.insert({c, slot});
                        for (Variable* v : bound) {
                            if (lw.omitted_element_temps_.count(v)) {
                                v->lives_with_declaration = false;
                                continue;
                            }
                            TypePtr e = v->type;
                            const bool array = e && e->kind == TypeKind::Array;
                            while (e && e->kind == TypeKind::Array) e = e->array.elem;
                            if (array && e && e->kind == TypeKind::Struct
                                && lw.class_needs_destruction(e->class_def))
                                lost = v;
                        }
                        // The elements of a list are destroyed there as well
                        // ([dcl.init.list]/6): refused where no constructor is.
                        if (lost)
                            c->field_init_ir[slot] = lw.hard_placeholder(
                                src, "default member initializer: the array of an initializer_list "
                                     "that lives until the constructor exits");
                    }
                    std::vector<Variable*> temps = frame.close();
                    if (temps.empty() || slot >= c->field_init_ir.size()
                        || !c->field_init_ir[slot]
                        || c->field_init_ir[slot]->kind == IrKind::Placeholder)
                        return;
                    std::vector<Variable*> rev =
                        init_temps_to_destroy(temps, *c->field_init_ir[slot]);
                    if (rev.empty()) return;
                    // What an omitted element binds outlives the other
                    // temporaries of its initializer.
                    std::stable_partition(rev.begin(), rev.end(), [&](Variable* v) {
                        return !lw.omitted_element_temps_.count(v);
                    });
                    IrNode* roots[1] = {c->field_init_ir[slot].get()};
                    std::vector<IrNodePtr> dtors =
                        lw.emit_frame_temp_dtors(rev, roots, roots + 1, src);
                    if (dtors.empty()) return;
                    auto blk = lw.make_node(IrKind::Block, src);
                    for (auto& d : dtors) blk->children.push_back(std::move(d));
                    if (c->field_init_cleanup.size() <= slot)
                        c->field_init_cleanup.resize(slot + 1);
                    c->field_init_cleanup[slot] = std::move(blk);
                }
            } nsdmi_init_frame{*this, cls.get(), i, *ast};
            TypePtr field_t = cls->fields[i].type;
            Class* field_cls = (field_t && field_t->kind == TypeKind::Struct) ? field_t->class_def : nullptr;
            IrNodePtr ir = default_member_initializer_value(cls.get(), i, *ast);
            current_scope_ = saved;
            current_fn_ = saved_fn;
            current_class_ = saved_cls;
            this_var_ = saved_this;
            if (!ir) continue;
            // #1051 C5 — the four class-typed NSDMI routes above are
            // selected on `field_cls`, i.e. on the SLOT's class, which
            // is KNOWN here; when every one of them declines, the
            // generic `to_rvalue(lower_expr(...))` fallback stores its
            // result into a Struct-shaped slot whatever that result is.
            // With no usable type on it that is the wrong-shape trap
            // #680 and #1092 each closed for one initialiser FORM —
            // a bare payload in a class slot, which `default_value`
            // then hands to the first `FieldAccess` — reopened here by
            // a missing type rather than by a missing route. This is
            // the `ClassAnswer::Yes` half: the decision is the slot's,
            // and a TYPED value keeps every existing path (a known type
            // that is simply not `field_cls` is the "conversion
            // declined" row and is none of this guard's business).
            //
            // The refusal must be HARD. The store two comments down
            // deliberately DROPS a soft Placeholder and zero-fills
            // (#466: a closure's init-capture is unlowerable outside
            // its function and arrives through Construct instead), so
            // a soft one here would be the same silence in a new
            // spelling. `int_value = 1` is the documented mark
            // (`hard_placeholder`, lower_internal.h); minting it on the
            // funnel's own node keeps ONE reason spelling and ONE
            // census tally for the firing.
            if (field_cls && ir->kind != IrKind::Placeholder) {
                if (IrNodePtr ph = require_typed(
                        *this, *ir, TypePos::InitValue,
                        "default member initialiser of ", field_cls, *ast)) {
                    ph->int_value = 1;      // #1106 — survive the drop below
                    ir = std::move(ph);
                }
            }
            // Mirror lower_global_initializers: never store a
            // Placeholder init — `default_value` would evaluate it
            // and boom. The canonical case is a closure class whose
            // init-capture references an enclosing-function local
            // (unlowerable outside that function); the capture
            // value arrives via the Construct/ctor path instead,
            // so zero-fill is the right default here. #466.
            // #1106 — except a HARD one (`hard_placeholder`): a
            // declared-only ctor behind `P p{7, 3};` must trap when the
            // member is built, not zero-fill.
            if (ir->kind == IrKind::Placeholder && ir->int_value != 1) {
                continue;
            }
            cls->field_init_ir[i] = std::move(ir);
            // #704 — sibling-reading scalar slot: the ctor prologue
            // and the aggregate assign route re-evaluate this
            // initializer over the storage they run on, so a backend
            // must not evaluate it eagerly when a constructor is
            // about to run (`Class::field_init_sibling`). Same
            // carve-outs as `emit_sibling_reading_member_init` /
            // `emit_unsupplied_sibling_nsdmi`.
            if (origin == cls.get()
                && field_t
                && field_t->kind != TypeKind::Struct
                && field_t->kind != TypeKind::Array
                && field_t->kind != TypeKind::Reference
                && reads_class_member(*ast)) {
                cls->field_init_sibling[i] = true;
            }
        }
        // Publish the receiver only if some initializer actually
        // reads through it — see `Class::field_init_this`.
        if (self) {
            for (const auto& fi : cls->field_init_ir) {
                if (fi && ir_uses_var(*fi, self)) {
                    cls->field_init_this = self;
                    break;
                }
            }
        }
    }
    // #1243 — publish the hidden IL backing arrays, same flush
    // `lower_global_initializers` performs.
    for (auto& g : pending_il_globals) {
        module_->globals.push_back(std::move(g));
    }
}

namespace {
// #2116 — does the subtree hold a `Return`? (A closure body is its own
// Function, so a destructor's IR body never nests another function's.)
bool ir_subtree_has_return(const IrNode* n) {
    if (!n) return false;
    if (n->kind == IrKind::Return) return true;
    for (const auto& c : n->children)
        if (ir_subtree_has_return(c.get())) return true;
    return false;
}
}  // namespace

// Walk every dtor body and append `Call(member_dtor, &this->field)`
// for each class-typed field, in reverse declaration order. Runs
// after `lower_bodies` so user-written code (including any
// already-injected scope-exit dtor calls for the dtor's own locals)
// sits ahead of the member-destruction tail. Reverse order matches
// the C++ rule from [class.dtor].
//
// #2116 — [class.dtor]/13: the members and bases are destroyed after
// the body however the body ends, and a `return;` in the body is one
// way to end it. Appended as trailing STATEMENTS, the tail was skipped
// by an early return — `InstanceRegistry::~InstanceRegistry() { if
// (!keydbg::enabled()) return; … }` (instantiate.cpp) never destroyed
// its registry under self-interpretation, every Instance and every
// instance tree leaked. A body that holds a `Return` is therefore
// wrapped: `Block { <body> ; cleanup: <tail> }` — a Block's cleanup
// runs on every exit (ir.h), after the body's own scopes have run
// theirs, which is the standard's order. So is a body whose top-level
// Block owns automatic objects (below). Any other body keeps the
// trailing statements (the same order, the same IR as before).
void Lowerer::append_member_destruction_to_dtors() {
    for (const auto& fn : module_->functions) {
        if (!fn || !fn->is_destructor) continue;
        if (!fn->body) continue;
        Class* cls = fn->owning_class;
        if (!cls) continue;
        Variable* this_var = fn->params.empty()
                                 ? nullptr
                                 : fn->params.front().get();
        if (!this_var) continue;
        // #3207 — a FUNCTION-TRY-BLOCK body (`~X() try { … } catch (…) { … }`)
        // is a bare Try. The members and bases are destroyed inside the
        // guarded region, before a handler is entered ([except.ctor]/3,
        // [except.handle]/11), so the tail built below becomes a cleanup of
        // the try block; and control reaching the end of a handler rethrows
        // ([except.handle]/13) — a `return;` in it does not.
        IrNodePtr function_try;
        if (fn->body->kind == IrKind::Try) {
            const Node* src = cls->ast_back ? cls->ast_back : this_var->ast_back;
            if (!src || fn->body->children.empty() || !fn->body->children[0]) continue;
            function_try = std::move(fn->body);
            for (std::size_t k = 1; k < function_try->children.size(); ++k) {
                IrNode* h = function_try->children[k].get();
                if (h && h->kind == IrKind::Catch && !h->children.empty()
                    && h->children[0] && h->children[0]->kind == IrKind::Block)
                {
                    // The rethrow follows the handler's block: its locals
                    // are destroyed before the exception is in flight again.
                    auto outer = make_node(IrKind::Block, *src);
                    outer->children.push_back(std::move(h->children[0]));
                    outer->children.push_back(make_node(IrKind::Throw, *src));
                    h->children[0] = std::move(outer);
                }
            }
            fn->body = std::move(function_try->children[0]);
        }
        // The body's own TOP-LEVEL automatic objects are its Block's
        // `cleanup`, which runs when that Block exits — AFTER trailing
        // statements, so a trailing tail destroyed the members FIRST
        // (`~C() { std::lock_guard g(mu_); }` would unlock a destroyed
        // `mu_`). Such a body is wrapped too.
        // #2484 — so is the body of a POTENTIALLY-THROWING destructor
        // ([except.spec]/8, decided by
        // `decide_implicit_destructor_exception_specs`): the members and
        // bases are destroyed however the body ends — an exception
        // included ([except.ctor]/3) — and a member's destructor that
        // exits by one leaves the rest of the tail to run under it (the
        // interpreter runs a Block's pending cleanup on that exception,
        // [except.ctor]/2). A non-throwing destructor's exception ends
        // in std::terminate whatever its tail.
        const bool early_exit = function_try || ir_subtree_has_return(fn->body.get())
                                || !fn->body->cleanup.empty()
                                || !fn->is_noexcept;
        const std::size_t tail_begin = fn->body->children.size();
        // Walk the class's OWN fields (not inherited ones — those
        // get destroyed transitively by the base dtor calls
        // appended below). Reverse declaration order per
        // [class.dtor].
        for (std::size_t i = cls->fields.size(); i > 0; --i) {
            const std::size_t idx = i - 1;
            if (cls->field_origin[idx] != cls) continue;  // inherited
            // [class.dtor]/13 destroys the NON-VARIANT members only: a
            // member of a union (or of an anonymous union of this class)
            // is the user's to destroy — which one is alive, the class
            // cannot know. Destroying it here ran `~S` on the member of
            // a union whose active member was an `int` (#2300 T7c-2c
            // review r1: a double destruction once bytes made it loud).
            if (idx < cls->field_union_rep.size() && cls->field_union_rep[idx] >= 0)
                continue;
            TypePtr ft = cls->fields[idx].type;
            if (!ft) continue;
            // #1012 — an ARRAY member of class type is `N` subobjects,
            // each of which must be destroyed ([class.dtor]/8, reverse
            // index order). The walk below only recognised a `Struct`
            // field, so `struct Pair { T a[2]; };` ran NO destructor at
            // all for its two elements — an RAII counter never came
            // back down and an owning element leaked. The elements
            // ARE constructed (`emit_class_aggregate_assigns`' array
            // arm builds them), so this was a one-sided loss.
            if (ft->kind == TypeKind::Array) {
                if (auto arr = emit_member_array_dtor_calls(*fn, this_var, cls,
                                                            idx)) {
                    fn->body->children.push_back(std::move(arr));
                }
                continue;
            }
            if (ft->kind != TypeKind::Struct || !ft->class_def) continue;
            Function* member_dtor = find_dtor(ft->class_def);
            if (!member_dtor) continue;
            fn->body->children.push_back(
                emit_member_dtor_call(this_var, cls, idx, member_dtor));
        }
        // Then call each direct non-virtual base's dtor in reverse
        // declaration order. Virtual bases are deliberately
        // skipped here — they're shared subobjects owned by the
        // most-derived class; their dtors fire at the complete-
        // destruction site via `build_complete_destruction`.
        for (std::size_t bi = cls->bases.size(); bi > 0; --bi) {
            const std::size_t idx = bi - 1;
            Class* base = cls->bases[idx];
            if (!base) continue;
            if (idx < cls->base_is_virtual.size()
                && cls->base_is_virtual[idx]) continue;
            Function* base_dtor = find_dtor(base);
            if (!base_dtor) continue;
            fn->body->children.push_back(
                emit_base_dtor_call(this_var, cls, base, base_dtor));
        }
        // #2300 T7d-3 review r1 F1 — the Itanium split (D1 / D2): the
        // destructor entered for a COMPLETE object (any call that is not a
        // base-subobject call: a scope exit, `delete`, an explicit
        // `p->~T()`, a virtual destructor call through a base) then
        // destroys the virtual bases, in the reverse of their construction
        // order ([class.dtor]/13); entered for a base subobject
        // (`ctor_subobject_call`) it leaves them to the complete object's.
        // The runtime guard is the constructors' `__most_derived`. The
        // complete-destruction sites no longer destroy virtual bases
        // themselves: this is the one place.
        if (!cls->virtual_subobjects.empty()) {
            if (!fn->most_derived_local) {
                auto md = std::make_unique<Variable>();
                md->name = st_.intern("__most_derived");
                md->type = module_->types.bool_t();
                md->start_loc = cls->start_loc;
                md->ast_back = this_var->ast_back;
                fn->most_derived_local = md.get();
                fn->locals.push_back(std::move(md));
            }
            const Node* src = this_var->ast_back ? this_var->ast_back : cls->ast_back;
            auto guard_body = src ? make_node(IrKind::Block, *src) : nullptr;
            for (auto it = cls->virtual_subobjects.rbegin();
                 guard_body && it != cls->virtual_subobjects.rend(); ++it) {
                Class* vb = *it;
                if (!vb) continue;
                Function* vd = find_dtor(vb);
                if (!vd) continue;
                if (IrNodePtr d = emit_base_dtor_call(this_var, cls, vb, vd))
                    guard_body->children.push_back(std::move(d));
            }
            if (guard_body && !guard_body->children.empty()) {
                stamp_complete_vbase_slots(*guard_body, cls);
                auto cond = make_node(IrKind::VarRef, *src);
                cond->var_ref = fn->most_derived_local;
                cond->type = fn->most_derived_local->type;
                auto if_stmt = make_node(IrKind::If, *src);
                if_stmt->children.push_back(std::move(cond));
                if_stmt->children.push_back(std::move(guard_body));
                fn->body->children.push_back(std::move(if_stmt));
            }
        }
        if (early_exit && fn->body->children.size() > tail_begin) {
            const Node* src = cls->ast_back ? cls->ast_back
                                            : this_var->ast_back;
            if (!src) continue;
            auto outer = make_node(IrKind::Block, *src);
            for (std::size_t k = tail_begin;
                 k < fn->body->children.size(); ++k) {
                if (fn->body->children[k])
                    outer->cleanup.push_back(
                        std::move(fn->body->children[k]));
            }
            fn->body->children.resize(tail_begin);
            outer->children.push_back(std::move(fn->body));
            fn->body = std::move(outer);
        }
        if (function_try) {
            auto wrap = make_node(IrKind::Block,
                                  cls->ast_back ? *cls->ast_back : *this_var->ast_back);
            function_try->children[0] = std::move(fn->body);
            wrap->children.push_back(std::move(function_try));
            fn->body = std::move(wrap);
        }
    }
}

namespace {

// The local a `cleanup` destructor statement destroys — the same
// first-child descent the interpreter's `cleanup_target` performs.
Variable* cleanup_stmt_target(const IrNode* c) {
    const IrNode* cur = c;
    while (cur && cur->kind != IrKind::VarRef && !cur->children.empty())
        cur = cur->children[0].get();
    return (cur && cur->kind == IrKind::VarRef) ? cur->var_ref : nullptr;
}

// Does this statement subtree introduce `v`'s storage? `VarDecl` for a
// named local, `Materialize` for a full-expression temp — the two
// shapes a `cleanup` entry can be paired with.
bool subtree_declares(const IrNode& n, const Variable* v) {
    if ((n.kind == IrKind::VarDecl || n.kind == IrKind::Materialize)
        && n.var_ref == v) return true;
    for (const auto& c : n.children)
        if (c && subtree_declares(*c, v)) return true;
    for (const auto& c : n.cleanup)
        if (c && subtree_declares(*c, v)) return true;
    return false;
}

}  // namespace

// [except.ctor]/3 (#764) — when a constructor exits by an exception,
// the base classes and non-static data members it had already fully
// constructed are destroyed, in reverse construction order. Nothing
// else destroys them: the complete object's own destructor never runs
// (the object never came into being — that is [except.ctor]/2, which
// `ctor_progress_*` already implements at the declaration site), so
// without this pass every RAII member of a class whose ctor can throw
// leaks.
//
// The shape emitted is the cleanup LADDER a real ABI unwinder builds,
// expressed as nested `Try`s whose `Catch` is a landing-pad cleanup
// (`guard_with_unwind_cleanup`; #3207: the exception is not caught by it,
// and one leaving it terminates). No runtime progress bookkeeping: WHICH
// subobjects are live is encoded in WHERE the throw came from.
//
//     Block {                      // outermost
//       <stmts up to subobject 0's init, inclusive>
//       Try { Block {
//         <stmts up to subobject 1's init, inclusive>
//         Try { Block { <the rest, incl. the ctor body> } }
//         Catch(...) { ~sub1(); throw; }
//       } }
//       Catch(...) { ~sub0(); throw; }
//     }
//
// A throw from the ctor body unwinds through every handler, giving
// ~sub1, ~sub0 — reverse construction order. A throw from subobject
// 1's own constructor is raised BEFORE the inner Try is entered, so
// only ~sub0 runs: a subobject whose constructor threw is not
// destroyed, and neither is one the sequence never reached. Both
// [except.ctor]/3 rules fall out of the nesting.
//
// Boundaries come from the `ctor_inits_slot` stamps the two prologue
// builders leave (`build_ctor_mem_init_prologue` for user-written
// ctors, `build_body` for synthesized ones). A destructible subobject
// with NO stamped statement — a class with a destructor but no
// reachable constructor — is constructed as soon as storage exists, so
// its boundary is the position of the preceding subobject's, which
// makes its handler cover everything that follows.
//
// A shared VIRTUAL base is in scope, but its handler entry is wrapped
// in `if (__most_derived)` — the same runtime flag that gates its
// initialisation — because an intermediate ctor entered as a base
// subobject never built it. All virtual bases share ONE boundary (the
// Phase-1 guard block's stamp): a throw from inside that block
// destroys none of them, the conservative direction (a leak, never a
// double-free). See docs/maps/lowerer.md.
// #2300 T7d-2b — [class.cdtor]/4: while a constructor or destructor of C
// runs, a virtual call on the object under construction dispatches to C's
// overriders. Itanium realises it by the vptr stores each ctor / dtor of a
// dynamic class makes (`InitVPtrs`, ir.h): in a constructor after the base
// subobjects are initialised (their ctors stored THEIR vtables) and before
// the members are (a member's initializer may call a virtual function of
// `this`, [class.base.init]/16), and at a destructor's entry (the members
// and bases are destroyed after the body, each base's dtor storing its own
// vtables again). The boundary is read off the statements' subobject stamps
// (`ctor_inits_slot`, the same the unwind ladder reads): after the last
// one that initialises a base subobject. A delegating constructor stores
// nothing — its target constructor did ([class.base.init]/6). Every
// constructor body takes this one pass, user-written and synthesized alike.
void Lowerer::insert_vptr_stores() {
    for (const auto& fn : module_->functions) {
        if (!fn || !fn->body || fn->body->kind != IrKind::Block) continue;
        if (!fn->is_constructor && !fn->is_destructor) continue;
        Class* cls = fn->owning_class;
        // A class has a vptr exactly when it is dynamic ([class.virtual]:
        // a virtual function, own or inherited, or a virtual base — T7d-2a's
        // predicate; the layouts are computed after lowering).
        if (!cls || !class_declares_dynamic(cls)) continue;
        Variable* this_var = fn->params.empty() ? nullptr : fn->params.front().get();
        if (!this_var || this_var->name != "this") continue;
        // A function-try-block wraps the whole body: the stores belong
        // inside it, where the prologue's statements are.
        IrNode* target = fn->body.get();
        if (target->children.size() == 1 && target->children[0]
            && target->children[0]->kind == IrKind::Try
            && !target->children[0]->children.empty()
            && target->children[0]->children[0]
            && target->children[0]->children[0]->kind == IrKind::Block) {
            target = target->children[0]->children[0].get();
        }
        std::size_t at = 0;
        if (fn->is_constructor) {
            bool delegating = false;
            for (std::size_t j = 0; j < target->children.size(); ++j) {
                const IrNode* s = target->children[j].get();
                if (!s) continue;
                if (s->ctor_inits_slot == kCtorInitsAllSlots) { delegating = true; break; }
                if (s->ctor_inits_slot < 0) continue;
                const std::size_t slot = static_cast<std::size_t>(s->ctor_inits_slot);
                const Class* origin = slot < cls->field_origin.size()
                                          ? cls->field_origin[slot] : nullptr;
                if (origin && origin != cls) at = j + 1;   // a base subobject
            }
            if (delegating) continue;
        }
        const Node* src = fn->ast_back ? fn->ast_back : cls->ast_back;
        if (!src) continue;
        auto store = make_node(IrKind::InitVPtrs, *src);
        store->class_ref = cls;
        auto self = make_node(IrKind::VarRef, *src);
        self->var_ref = this_var;
        self->type = this_var->type;
        store->children.push_back(std::move(self));
        target->children.insert(target->children.begin()
                                    + static_cast<std::ptrdiff_t>(at),
                                std::move(store));
    }
}

// #2483 — [except.ctor]/4: "If the compound-statement of the
// function-body of a delegating constructor for an object exits via an
// exception, the object's destructor is invoked." Once the target
// constructor returned, the object IS constructed, so the rest of the
// body runs under an unwind cleanup that calls `~X` on it — its body, then
// its members and bases; the per-subobject rungs the general
// ladder would give the delegation boundary destroyed the subobjects
// but never ran `~X`'s own body. Entered as a base subobject (the
// runtime `__most_derived` is false) the destructor is the base-object
// one, which leaves the virtual bases to the complete object's
// constructor; entered for the complete object it destroys them too
// (the D1 / D2 split, `append_member_destruction_to_dtors`). A throw
// from the target constructor itself is raised before the `Try` is
// entered: the target's own ladder unwinds what it built, and `~X` does
// not run. Returns false (nothing done) when `fn` does not delegate or
// destroying an `X` runs nothing.
bool Lowerer::wrap_delegating_ctor_for_unwind(Function& fn, Class& cls,
                                              Variable& this_var) {
    IrNode* target = fn.body.get();
    if (target->children.size() == 1 && target->children[0]
        && target->children[0]->kind == IrKind::Try
        && !target->children[0]->children.empty()
        && target->children[0]->children[0]
        && target->children[0]->children[0]->kind == IrKind::Block) {
        target = target->children[0]->children[0].get();
    }
    std::size_t deleg = SIZE_MAX;
    for (std::size_t j = 0; j < target->children.size(); ++j) {
        const IrNode* s = target->children[j].get();
        if (s && s->ctor_inits_slot == kCtorInitsAllSlots) { deleg = j; break; }
    }
    if (deleg == SIZE_MAX) return false;
    if (!class_needs_destruction(&cls)) return false;
    Function* dtor = find_dtor(&cls);
    if (!dtor) return false;
    const Node* src = fn.ast_back ? fn.ast_back : cls.ast_back;
    if (!src) return false;
    // Nothing after the delegation: nothing can throw past it.
    if (deleg + 1 >= target->children.size() && target->cleanup.empty())
        return true;

    auto dtor_call = [&](bool subobject) {
        auto this_ref = make_node(IrKind::VarRef, *src);
        this_ref->var_ref = &this_var;
        this_ref->type = this_var.type;
        auto call = make_node(IrKind::Call, *src);
        call->callee = dtor;
        call->type = module_->types.void_t();
        call->ctor_subobject_call = subobject;
        call->children.push_back(std::move(this_ref));
        auto stmt = make_node(IrKind::ExprStmt, *src);
        stmt->children.push_back(std::move(call));
        return stmt;
    };
    auto handler_body = make_node(IrKind::Block, *src);
    if (fn.most_derived_local) {
        auto cond = make_node(IrKind::VarRef, *src);
        cond->var_ref = fn.most_derived_local;
        cond->type = fn.most_derived_local->type;
        auto complete = make_node(IrKind::Block, *src);
        complete->children.push_back(dtor_call(false));
        auto as_base = make_node(IrKind::Block, *src);
        as_base->children.push_back(dtor_call(true));
        auto if_stmt = make_node(IrKind::If, *src);
        if_stmt->children.push_back(std::move(cond));
        if_stmt->children.push_back(std::move(complete));
        if_stmt->children.push_back(std::move(as_base));
        handler_body->children.push_back(std::move(if_stmt));
    } else {
        handler_body->children.push_back(dtor_call(false));
    }

    // Statements through the delegation stay outside; the body's rest —
    // and the scope-exit destruction of what it declares, so a body
    // local dies BEFORE `~X` runs — moves into the guarded Block.
    std::vector<IrNodePtr> stmts = std::move(target->children);
    std::vector<IrNodePtr> saved_cleanup = std::move(target->cleanup);
    target->children.clear();
    target->cleanup.clear();
    auto inner = make_node(IrKind::Block, *src);
    for (std::size_t j = deleg + 1; j < stmts.size(); ++j)
        if (stmts[j]) inner->children.push_back(std::move(stmts[j]));
    for (auto& cl : saved_cleanup) {
        if (!cl) continue;
        bool outer = false;
        if (Variable* v = cleanup_stmt_target(cl.get())) {
            for (std::size_t j = 0; j <= deleg; ++j)
                if (stmts[j] && subtree_declares(*stmts[j], v)) { outer = true; break; }
        }
        (outer ? target->cleanup : inner->cleanup).push_back(std::move(cl));
    }
    for (std::size_t j = 0; j <= deleg; ++j)
        if (stmts[j]) target->children.push_back(std::move(stmts[j]));
    target->children.push_back(
        guard_with_unwind_cleanup(std::move(inner), std::move(handler_body), *src));
    return true;
}

// #2483 — [except.ctor]/3, the virtual bases of the most-derived object
// included: Phase 1 builds them inside ONE `if (__most_derived) { … }`
// block, which the ladder treats as a single boundary, so a throw from
// the second virtual base's constructor destroyed none of them — the
// first, fully constructed, leaked. Each virtual base's last statement in
// that block carries its slot (`build_ctor_mem_init_prologue`); here the
// block's own statements get a ladder of their own: after the virtual
// base `V` whose destruction runs code, the rest of the block runs under
// an unwind cleanup that destroys `V`. Inside the block this
// constructor is the most-derived one, so no runtime guard is needed.
// Once the block completes, the ladder's shared boundary takes over.
void Lowerer::ladder_vbase_block(Function& fn, Class& cls, Variable& this_var,
                                 IrNode& target) {
    if (cls.virtual_subobjects.empty() || !fn.most_derived_local) return;
    const Node* src = fn.ast_back ? fn.ast_back : cls.ast_back;
    if (!src) return;
    auto vbase_of = [&](int slot) -> Class* {
        if (slot < 0 || static_cast<std::size_t>(slot) >= cls.field_origin.size())
            return nullptr;
        Class* o = cls.field_origin[static_cast<std::size_t>(slot)];
        for (Class* vb : cls.virtual_subobjects)
            if (vb == o) return o;
        return nullptr;
    };
    for (auto& top : target.children) {
        if (!top || top->kind != IrKind::If || top->children.size() != 2
            || !top->children[0] || top->children[0]->kind != IrKind::VarRef
            || top->children[0]->var_ref != fn.most_derived_local
            || !top->children[1] || top->children[1]->kind != IrKind::Block)
            continue;
        IrNode& blk = *top->children[1];
        // (statement index, its virtual base) for every stamped statement
        // whose base needs destroying, in construction order.
        std::vector<std::pair<std::size_t, Class*>> cuts;
        for (std::size_t j = 0; j < blk.children.size(); ++j) {
            const IrNode* s = blk.children[j].get();
            if (!s) continue;
            Class* vb = vbase_of(s->ctor_inits_slot);
            if (vb && find_dtor(vb)) cuts.push_back({j, vb});
        }
        // The last one's rest would be empty: nothing after it can throw.
        while (!cuts.empty() && cuts.back().first + 1 >= blk.children.size())
            cuts.pop_back();
        if (cuts.empty()) continue;
        std::vector<IrNodePtr> stmts = std::move(blk.children);
        blk.children.clear();
        // Innermost-out: the statements after the last cut, then each
        // cut's Try around everything after it.
        auto inner = make_node(IrKind::Block, *src);
        for (std::size_t j = cuts.back().first + 1; j < stmts.size(); ++j)
            if (stmts[j]) inner->children.push_back(std::move(stmts[j]));
        for (std::size_t k = cuts.size(); k-- > 0;) {
            IrNodePtr d = emit_base_dtor_call(&this_var, &cls, cuts[k].second,
                                              find_dtor(cuts[k].second));
            auto outer = make_node(IrKind::Block, *src);
            const std::size_t from = k == 0 ? 0 : cuts[k - 1].first + 1;
            for (std::size_t j = from; j <= cuts[k].first; ++j)
                if (stmts[j]) outer->children.push_back(std::move(stmts[j]));
            if (d) {
                stamp_complete_vbase_slots(*d, &cls);
                auto handler_body = make_node(IrKind::Block, *src);
                handler_body->children.push_back(std::move(d));
                outer->children.push_back(guard_with_unwind_cleanup(
                    std::move(inner), std::move(handler_body), *src));
            } else {
                for (auto& c : inner->children) outer->children.push_back(std::move(c));
            }
            inner = std::move(outer);
        }
        blk.children = std::move(inner->children);
    }
}

void Lowerer::wrap_ctors_for_subobject_unwind() {
    // `array` (#3171): a class-ARRAY member, destroyed element-wise.
    // `guarded`: its handler destroys only the elements whose
    // construction statement completed — the #696 progress marks, owned
    // by `this` at flat indices `progress_base + k` — because its rung
    // starts BEFORE its first element, where a later element's throw
    // must unwind the ones already built ([except.ctor]/3).
    struct Sub {
        std::size_t slot; Class* base; Function* dtor; bool virt;
        bool array = false; bool guarded = false;
        std::size_t progress_base = 0;
    };
    for (const auto& fn : module_->functions) {
        if (!fn || !fn->is_constructor || !fn->body) continue;
        if (fn->body->kind != IrKind::Block) continue;
        Class* cls = fn->owning_class;
        if (!cls) continue;
        Variable* this_var = fn->params.empty()
                                 ? nullptr : fn->params.front().get();
        if (!this_var) continue;

        // Destructible subobjects in CONSTRUCTION order.
        // `cls->fields` is laid out [virtual bases][direct non-virtual
        // bases][own members], which IS [class.base.init]/13 order.
        std::vector<Sub> subs;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            Class* origin = i < cls->field_origin.size()
                                ? cls->field_origin[i] : nullptr;
            if (!origin) continue;
            if (origin == cls) {
                TypePtr ft = cls->fields[i].type;
                if (ft && ft->kind == TypeKind::Array
                    && array_element_needs_dtor_call(ft)) {
                    Sub a{i, nullptr, nullptr, false};
                    a.array = true;
                    subs.push_back(a);
                    continue;
                }
                if (!ft || ft->kind != TypeKind::Struct
                    || !ft->class_def) continue;
                if (Function* d = find_dtor(ft->class_def))
                    subs.push_back({i, nullptr, d, false});
                continue;
            }
            // A SHARED virtual base subobject: only the most-derived
            // constructor built it ([class.base.init]/13), so only the
            // most-derived one may destroy it — hence the runtime
            // `__most_derived` guard, and hence the skip when this
            // ctor has no such local to read.
            bool is_vbase = false;
            for (Class* vb : cls->virtual_subobjects)
                if (vb == origin) { is_vbase = true; break; }
            if (is_vbase) {
                if (!fn->most_derived_local) continue;
                if (Function* d = find_dtor(origin))
                    subs.push_back({i, origin, d, true});
                continue;
            }
            // A base subobject slot. Only a DIRECT NON-VIRTUAL base
            // is this constructor's to destroy.
            bool direct_nv = false;
            for (std::size_t bi = 0; bi < cls->bases.size(); ++bi) {
                if (cls->bases[bi] != origin) continue;
                direct_nv = !(bi < cls->base_is_virtual.size()
                              && cls->base_is_virtual[bi]);
                break;
            }
            if (!direct_nv) continue;
            if (Function* d = find_dtor(origin))
                subs.push_back({i, origin, d, false});
        }
        if (wrap_delegating_ctor_for_unwind(*fn, *cls, *this_var)) continue;
        if (subs.empty()) continue;

        // A constructor function-try-block already wraps the whole
        // body; [except.handle]/14 puts the subobject destruction
        // BEFORE its handler runs, so the ladder belongs inside the
        // try body, not around it.
        IrNode* target = fn->body.get();
        if (target->children.size() == 1 && target->children[0]
            && target->children[0]->kind == IrKind::Try
            && !target->children[0]->children.empty()
            && target->children[0]->children[0]
            && target->children[0]->children[0]->kind == IrKind::Block) {
            target = target->children[0]->children[0].get();
        }
        ladder_vbase_block(*fn, *cls, *this_var, *target);

        // Where each subobject becomes constructed, as an index INTO
        // the statement list (the boundary sits just after it).
        const std::size_t nstmt = target->children.size();
        // [except.ctor]/3 destroys every subobject whose initialization
        // COMPLETED. A non-variant member without a mem-initializer is
        // still default-initialized (its boundary is where the scan
        // stands); a VARIANT member without one is not initialized at all
        // — only the member the constructor names is (#2300 T7c-2c review
        // r2, R2-2: `union { S s; int i; }` with `: i(0)` never builds `s`,
        // with `: s(1)` it does and `~S` must run).
        {
            std::vector<Sub> kept;
            for (const Sub& sb : subs) {
                const bool variant = !sb.base && sb.slot < cls->field_union_rep.size()
                                     && cls->field_union_rep[sb.slot] >= 0;
                bool named = !variant;
                for (std::size_t j = 0; !named && j < nstmt; ++j) {
                    const IrNode* s = target->children[j].get();
                    if (s && s->ctor_inits_slot >= 0
                        && static_cast<std::size_t>(s->ctor_inits_slot) == sb.slot)
                        named = true;
                }
                if (named) kept.push_back(sb);
            }
            subs.swap(kept);
        }
        if (subs.empty()) continue;
        std::vector<std::size_t> cut(subs.size(), 0);
        std::vector<bool> keep(subs.size(), true);
        std::size_t scan = 0;
        std::size_t next_progress_base = 0;
        for (std::size_t k = 0; k < subs.size(); ++k) {
            std::size_t found = SIZE_MAX;
            bool all = false;
            for (std::size_t j = scan; j < nstmt; ++j) {
                const IrNode* s = target->children[j].get();
                if (!s) continue;
                if (s->ctor_inits_slot == kCtorInitsAllSlots) {
                    found = j; all = true; break;
                }
                if (s->ctor_inits_slot >= 0
                    && static_cast<std::size_t>(s->ctor_inits_slot)
                           == subs[k].slot) { found = j; break; }
            }
            if (subs[k].array && !all) {
                // #3171 — the element statements of this member, by flat
                // index. Its rung starts where its init STARTS (`scan`),
                // each element statement marks its slot, and the handler
                // is guarded by the marks. Taken only when every element
                // has exactly ONE recognised construction statement;
                // anything else keeps the member out of the ladder, as
                // before.
                std::vector<std::pair<IrNode*, std::size_t>> elems;
                const std::size_t upto = found == SIZE_MAX ? nstmt : found + 1;
                for (std::size_t j = scan; j < upto; ++j)
                    if (target->children[j])
                        collect_member_element_inits(*target->children[j],
                                                     this_var, cls,
                                                     subs[k].slot, elems);
                const std::size_t total = array_flat_len(cls->fields[subs[k].slot].type);
                std::vector<int> seen(total, 0);
                bool exact = total > 0 && elems.size() == total;
                for (const auto& e : elems)
                    if (e.second >= total || seen[e.second]++) exact = false;
                if (found == SIZE_MAX) {
                    // No statement builds it: constructed with its
                    // storage, like a class member with no stamp — but
                    // only when no element statement exists at all.
                    if (!elems.empty()) keep[k] = false;
                    cut[k] = scan;
                    continue;
                }
                if (elems.empty() && target->children[found]
                    && (target->children[found]->kind == IrKind::NsdmiInit
                        || builds_elements_in_loop(*target->children[found])
                        || stores_whole_member(*target->children[found], cls, subs[k].slot))) {
                    // #3173 — a default member initializer (or a loop,
                    // #1161) builds the whole array in ONE statement, so it is constructed
                    // just after it, like a class member: a later
                    // subobject's throw destroys every element.
                    cut[k] = found + 1;
                    scan = found + 1;
                    continue;
                }
                if (exact) {
                    subs[k].guarded = true;
                    subs[k].progress_base = next_progress_base;
                    next_progress_base += total;
                    for (const auto& e : elems)
                        mark_ctor_progress(*e.first, this_var,
                                           subs[k].progress_base + e.second);
                    cut[k] = scan;
                } else {
                    keep[k] = false;
                    cut[k] = found + 1;
                }
                scan = found + 1;
                continue;
            }
            if (found == SIZE_MAX) { cut[k] = scan; continue; }
            cut[k] = found + 1;
            // A delegating call is the boundary for EVERY remaining
            // subobject, so leave the scan sitting on it.
            scan = all ? found : found + 1;
        }
        {
            std::vector<Sub> ks;
            std::vector<std::size_t> kc;
            for (std::size_t k = 0; k < subs.size(); ++k)
                if (keep[k]) { ks.push_back(subs[k]); kc.push_back(cut[k]); }
            subs.swap(ks);
            cut.swap(kc);
        }
        if (subs.empty()) continue;

        // Group subobjects that share a boundary; `cut` is
        // non-decreasing, so consecutive runs are the groups.
        std::vector<std::pair<std::size_t, std::vector<Sub>>> levels;
        for (std::size_t k = 0; k < subs.size(); ++k) {
            if (levels.empty() || levels.back().first != cut[k])
                levels.push_back({cut[k], {}});
            levels.back().second.push_back(subs[k]);
        }

        const Node* src = fn->ast_back ? fn->ast_back : cls->ast_back;
        if (!src) continue;

        std::vector<IrNodePtr> stmts = std::move(target->children);
        std::vector<IrNodePtr> saved_cleanup = std::move(target->cleanup);
        target->children.clear();
        target->cleanup.clear();

        // Route each scope-exit dtor to the nesting level that ends up
        // holding its variable's declaration, so a ctor-body RAII local
        // still dies BEFORE the members (its level is inside theirs) and
        // a temp built by an early mem-initializer still dies at all.
        // Level i covers statements [start_i, cut_i); the last level
        // (index levels.size()) covers the tail.
        const std::size_t nlevels = levels.size() + 1;
        std::vector<std::vector<IrNodePtr>> level_cleanup(nlevels);
        for (auto& cl : saved_cleanup) {
            if (!cl) continue;
            std::size_t lvl = nlevels - 1;
            if (Variable* v = cleanup_stmt_target(cl.get())) {
                for (std::size_t j = 0; j < stmts.size(); ++j) {
                    if (!stmts[j] || !subtree_declares(*stmts[j], v)) continue;
                    for (std::size_t li = 0; li < levels.size(); ++li)
                        if (j < levels[li].first) { lvl = li; break; }
                    break;
                }
            }
            level_cleanup[lvl].push_back(std::move(cl));
        }
        // What a member's initializer extended ends behind that member and
        // before the members initialised earlier.
        for (std::size_t li = 0; li < nlevels; ++li)
            for (IrNodePtr& end : take_constructor_exit(*fn, stmts, li == 0 ? 0 : levels[li - 1].first,
                                                        li + 1 == nlevels ? stmts.size() : levels[li].first))
                level_cleanup[li].push_back(std::move(end));

        // Assemble innermost-out.
        auto inner = make_node(IrKind::Block, *src);
        for (std::size_t j = levels.back().first; j < stmts.size(); ++j)
            if (stmts[j]) inner->children.push_back(std::move(stmts[j]));
        inner->cleanup = std::move(level_cleanup[nlevels - 1]);
        for (std::size_t li = levels.size(); li > 0; --li) {
            const std::size_t i = li - 1;
            auto handler_body = make_node(IrKind::Block, *src);
            const auto& group = levels[i].second;
            for (std::size_t g = group.size(); g > 0; --g) {
                const Sub& s = group[g - 1];
                IrNodePtr d = s.array
                    ? emit_member_array_dtor_calls(
                          *fn, this_var, cls, s.slot,
                          s.guarded ? this_var : nullptr, s.progress_base)
                    : s.base
                    ? emit_base_dtor_call(this_var, cls, s.base, s.dtor)
                    : emit_member_dtor_call(this_var, cls, s.slot, s.dtor);
                if (!d) continue;
                if (s.virt) {
                    // `if (__most_derived) { ~V(); }` — an
                    // intermediate ctor invoked as a base subobject
                    // never built the shared virtual base and must
                    // not tear it down.
                    auto cond = make_node(IrKind::VarRef, *src);
                    cond->var_ref = fn->most_derived_local;
                    cond->type = fn->most_derived_local->type;
                    auto guard_body = make_node(IrKind::Block, *src);
                    stamp_complete_vbase_slots(*d, cls);
                    guard_body->children.push_back(std::move(d));
                    auto if_stmt = make_node(IrKind::If, *src);
                    if_stmt->children.push_back(std::move(cond));
                    if_stmt->children.push_back(std::move(guard_body));
                    d = std::move(if_stmt);
                }
                handler_body->children.push_back(std::move(d));
            }
            // The exception goes on: the next cleanup out adds its own
            // subobjects.
            auto guarded = guard_with_unwind_cleanup(std::move(inner),
                                                     std::move(handler_body), *src);

            auto outer = make_node(IrKind::Block, *src);
            const std::size_t from = (i == 0) ? 0 : levels[i - 1].first;
            for (std::size_t j = from; j < levels[i].first; ++j)
                if (stmts[j]) outer->children.push_back(std::move(stmts[j]));
            outer->children.push_back(std::move(guarded));
            outer->cleanup = std::move(level_cleanup[i]);
            inner = std::move(outer);
        }
        target->children = std::move(inner->children);
        target->cleanup = std::move(inner->cleanup);
    }
}

// Build `Call(~Base, &this->base_subobject)`. The base subobject
// lives at the slot in `derived->fields` whose origin == base;
// FieldAccess into that slot yields the nested base Value, and
// taking its address gives the `Base*` the dtor expects. With the
// nested layout, the base dtor then indexes into its own subobj
// payload using its own (subobj-mode) field indices — no offset
// arithmetic on the pointer.
void Lowerer::stamp_complete_vbase_slots(IrNode& n, const Class* cls) {
    for (auto& c : n.children)
        if (c) stamp_complete_vbase_slots(*c, cls);
    if (n.kind != IrKind::FieldAccess || n.class_ref != cls
        || n.field_index >= cls->virtual_subobjects.size() || n.children.empty()
        || !n.children[0])
        return;
    const IrNode& obj = *n.children[0];
    if (obj.kind != IrKind::UnaryOp || obj.un_op != UnOp::Deref || obj.children.size() != 1
        || !obj.children[0])
        return;
    // `*this`: a read of the hidden parameter (a user-written `this`,
    // #2300 T7d-4 review r1 B3) or the parameter itself (emitted code).
    const IrNode* p = obj.children[0].get();
    if (p->kind == IrKind::LValueToRValue && p->children.size() == 1 && p->children[0])
        p = p->children[0].get();
    if (p->kind == IrKind::VarRef && p->var_ref && p->var_ref->name == "this")
        n.bool_value = true;
}

IrNodePtr Lowerer::emit_base_dtor_call(Variable* this_var, Class* derived,
                              Class* base, Function* dtor) {
    const Node* src = this_var->ast_back;
    if (!src) src = derived->ast_back;
    if (!src) return nullptr;
    std::size_t base_slot = SIZE_MAX;
    for (std::size_t i = 0; i < derived->fields.size(); ++i) {
        if (derived->field_origin[i] == base) {
            base_slot = i;
            break;
        }
    }
    if (base_slot == SIZE_MAX) return nullptr;

    auto this_ref = make_node(IrKind::VarRef, *src);
    this_ref->var_ref = this_var;
    this_ref->type = this_var->type;

    auto deref = make_node(IrKind::UnaryOp, *src);
    deref->un_op = UnOp::Deref;
    deref->type = module_->types.struct_of(derived);
    deref->children.push_back(std::move(this_ref));

    auto fa = make_node(IrKind::FieldAccess, *src);
    fa->class_ref = derived;
    fa->field_index = static_cast<std::uint32_t>(base_slot);
    fa->type = module_->types.struct_of(base);
    fa->children.push_back(std::move(deref));

    auto addr = make_node(IrKind::UnaryOp, *src);
    addr->un_op = UnOp::AddrOf;
    addr->type = module_->types.pointer_to(fa->type);
    addr->children.push_back(std::move(fa));

    auto call = make_node(IrKind::Call, *src);
    call->callee = dtor;
    call->type = module_->types.void_t();
    // #2300 T7d-3 — a base subobject's destructor: the caller's
    // construction context passes to it (Q4 a), so its `InitVPtrs` stores
    // the construction vtable of the base in the complete class.
    call->ctor_subobject_call = true;
    call->children.push_back(std::move(addr));

    auto stmt = make_node(IrKind::ExprStmt, *src);
    stmt->children.push_back(std::move(call));
    return stmt;
}

// Build the complete destruction sequence for a member subobject
// located at `this->field[field_idx]` of static type
// `cls->fields[field_idx].type`. Issues the primary
// `Call(~MemberType, &this->field)` and, since member subobjects
// are themselves complete objects (their virtual bases are owned
// by the member, not by the enclosing class), follows up with one
// call per virtual base in reverse construction order.
IrNodePtr Lowerer::emit_member_dtor_call(Variable* this_var, Class* cls,
                                std::size_t field_idx,
                                Function* dtor) {
    const Node* src = cls->ast_back;
    if (!src) src = this_var->ast_back;
    if (!src) return nullptr;
    TypePtr mem_type = cls->fields[field_idx].type;
    Class* mem_cls = (mem_type && mem_type->kind == TypeKind::Struct)
                         ? mem_type->class_def : nullptr;
    auto fresh_member_lvalue = [&]() -> IrNodePtr {
        auto this_ref = make_node(IrKind::VarRef, *src);
        this_ref->var_ref = this_var;
        this_ref->type = this_var->type;
        auto deref = make_node(IrKind::UnaryOp, *src);
        deref->un_op = UnOp::Deref;
        deref->type = module_->types.struct_of(cls);
        deref->children.push_back(std::move(this_ref));
        auto fa = make_node(IrKind::FieldAccess, *src);
        fa->class_ref = cls;
        fa->field_index = static_cast<std::uint32_t>(field_idx);
        fa->type = mem_type;
        fa->children.push_back(std::move(deref));
        return fa;
    };
    return build_complete_destruction(
        mem_cls, mem_type, dtor, fresh_member_lvalue, *src);
}

// #3171 — see lower_internal.h. Recognises exactly the shapes the
// constructor prologues emit for one element of an array member: the
// constructor call on its address (`emit_member_ctor_call`, the
// synthesized default / copy / move bodies) and the store of an element
// value (`emit_array_assigns`' funnel route, `M(a, b) : t{a, b}`). Any
// other shape is simply not collected, which keeps the member out of
// the ladder (the caller needs one statement per element).
void Lowerer::collect_member_element_inits(
        IrNode& stmt, Variable* this_var, Class* cls, std::size_t slot,
        std::vector<std::pair<IrNode*, std::size_t>>& out) {
    if (stmt.kind == IrKind::Block) {
        for (auto& c : stmt.children)
            if (c) collect_member_element_inits(*c, this_var, cls, slot, out);
        return;
    }
    if (stmt.kind != IrKind::ExprStmt || stmt.children.empty()
        || !stmt.children[0]) {
        return;
    }
    const IrNode& e = *stmt.children[0];
    const IrNode* lv = nullptr;
    if (e.kind == IrKind::Call && e.callee && e.callee->is_constructor
        && !e.children.empty() && e.children[0]
        && e.children[0]->kind == IrKind::UnaryOp
        && e.children[0]->un_op == UnOp::AddrOf
        && !e.children[0]->children.empty()) {
        lv = e.children[0]->children[0].get();
    } else if (e.kind == IrKind::Assign && !e.children.empty()) {
        lv = e.children[0].get();
    } else if (e.kind == IrKind::UnaryOp && e.un_op == UnOp::AddrOf
               && !e.children.empty()) {
        // C03 r2 — `&this->m[i];`: the completion statement the aggregate
        // ladder appends after an element built member by member
        // (`ladder_aggregate_init` with an array `root`).
        lv = e.children[0].get();
    }
    // The Subscript chain, innermost dimension first.
    std::vector<std::size_t> ix;
    while (lv && lv->kind == IrKind::Subscript && lv->children.size() == 2
           && lv->children[1] && lv->children[1]->kind == IrKind::IntConst
           && lv->children[1]->int_value >= 0) {
        ix.push_back(static_cast<std::size_t>(lv->children[1]->int_value));
        lv = lv->children[0].get();
    }
    if (ix.empty() || !lv || lv->kind != IrKind::FieldAccess
        || lv->class_ref != cls || lv->field_index != slot
        || lv->children.empty() || !lv->children[0]) {
        return;
    }
    const IrNode* obj = lv->children[0].get();
    if (obj->kind == IrKind::UnaryOp && obj->un_op == UnOp::Deref
        && !obj->children.empty()) {
        obj = obj->children[0].get();
    }
    if (!obj || obj->kind != IrKind::VarRef || obj->var_ref != this_var) return;
    std::vector<std::size_t> dims;   // outermost first
    for (TypePtr t = cls->fields[slot].type; t && t->kind == TypeKind::Array;
         t = t->array.elem) {
        dims.push_back(t->array.size);
    }
    if (ix.size() != dims.size()) return;
    std::reverse(ix.begin(), ix.end());
    std::size_t flat = 0;
    for (std::size_t d = 0; d < dims.size(); ++d) {
        if (ix[d] >= dims[d]) return;
        flat = flat * dims[d] + ix[d];
    }
    out.push_back({&stmt, flat});
}

// ---- the elements of a large array member, in a loop (#1161) ---------------

// A counter of elements, a local of `fn`.
Variable* Lowerer::element_counter(Function& fn, const Node& src) {
    auto v = std::make_unique<Variable>();
    v->name = "__arr_n";
    v->type = module_->types.int_t(::target::IntKind::Int);
    v->start_loc = src.start_loc;
    v->ast_back = &src;
    fn.locals.push_back(std::move(v));
    return fn.locals.back().get();
}

IrNodePtr Lowerer::counter_value(Variable* n, const Node& src) {
    auto r = make_node(IrKind::VarRef, src);
    r->var_ref = n;
    r->type = n->type;
    return to_rvalue(std::move(r));
}

IrNodePtr Lowerer::with_counter(BinOp op, Variable* n, std::size_t k, const Node& src) {   // `n op k`
    auto lit = make_node(IrKind::IntConst, src);
    lit->int_value = static_cast<std::int64_t>(k);
    lit->type = n->type;
    auto o = make_node(IrKind::BinaryOp, src);
    o->bin_op = op;
    o->type = op == BinOp::Lt || op == BinOp::Gt ? module_->types.bool_t() : n->type;
    o->children.push_back(counter_value(n, src));
    o->children.push_back(std::move(lit));
    return o;
}

IrNodePtr Lowerer::step_counter(UnOp op, Variable* n, const Node& src) {   // `op n;`
    auto r = make_node(IrKind::VarRef, src);
    r->var_ref = n;
    r->type = n->type;
    auto step = make_node(IrKind::UnaryOp, src);
    step->un_op = op;
    step->type = n->type;
    step->children.push_back(std::move(r));
    auto stmt = make_node(IrKind::ExprStmt, src);
    stmt->children.push_back(std::move(step));
    return stmt;
}

// The element of an array (`array` builds the lvalue) whose flat index `n`
// holds: `a[n / 12 % 5][n / 3 % 4][n % 3]`.
IrNodePtr Lowerer::element_at(const std::function<IrNodePtr()>& array, Variable* n, const Node& src) {
    IrNodePtr cur = array();
    std::size_t stride = array_flat_len(cur->type);
    for (bool outermost = true; cur->type && cur->type->kind == TypeKind::Array; outermost = false) {
        const std::size_t extent = cur->type->array.size;
        const TypePtr elem = cur->type->array.elem;
        stride /= extent;
        IrNodePtr index = stride == 1 ? counter_value(n, src) : with_counter(BinOp::Div, n, stride, src);
        if (!outermost) {
            auto lit = make_node(IrKind::IntConst, src);
            lit->int_value = static_cast<std::int64_t>(extent);
            lit->type = n->type;
            auto mod = make_node(IrKind::BinaryOp, src);
            mod->bin_op = BinOp::Mod;
            mod->type = n->type;
            mod->children.push_back(std::move(index));
            mod->children.push_back(std::move(lit));
            index = std::move(mod);
        }
        auto sub = make_node(IrKind::Subscript, src);
        sub->type = elem;
        sub->children.push_back(std::move(cur));
        sub->children.push_back(std::move(index));
        cur = std::move(sub);
    }
    return cur;
}

// Destroys the elements below `n`, the last first; with `from` the loop sets
// `n` to it at its start. Null: their destructor does nothing.
IrNodePtr Lowerer::destroy_elements_in_loop(const std::function<IrNodePtr()>& array, TypePtr type, Variable* n,
                                            std::size_t from, const Node& src) {
    TypePtr elem = type;
    while (elem && elem->kind == TypeKind::Array) elem = elem->array.elem;
    Function* dtor = elem && elem->kind == TypeKind::Struct && class_needs_destruction(elem->class_def)
                         ? find_dtor(elem->class_def) : nullptr;
    if (!dtor) return nullptr;
    IrNodePtr one = build_complete_destruction(elem->class_def, elem, dtor,
                                               [&] { return element_at(array, n, src); }, src);
    if (!one) return nullptr;
    auto body = make_node(IrKind::Block, src);
    body->children.push_back(step_counter(UnOp::PreDec, n, src));
    body->children.push_back(std::move(one));
    auto loop = make_node(from ? IrKind::For : IrKind::While, src);
    if (from) {
        auto decl = make_node(IrKind::VarDecl, src);
        decl->var_ref = n;
        auto lit = make_node(IrKind::IntConst, src);
        lit->int_value = static_cast<std::int64_t>(from);
        lit->type = n->type;
        decl->children.push_back(std::move(lit));
        loop->children.push_back(std::move(decl));
    }
    loop->children.push_back(with_counter(BinOp::Gt, n, 0, src));
    if (from) loop->children.push_back(nullptr);
    loop->children.push_back(std::move(body));
    return loop;
}

// Builds each element of an array with the statement `one(n)`, the first
// first; when one is left by an exception, those that are built end
// ([except.ctor]/3).
IrNodePtr Lowerer::build_elements_in_loop(Function& fn, const std::function<IrNodePtr()>& array, TypePtr type,
                                          const std::function<IrNodePtr(Variable*)>& one, const Node& src) {
    Variable* n = element_counter(fn, src);
    auto body = make_node(IrKind::Block, src);
    body->children.push_back(one(n));
    body->children.push_back(step_counter(UnOp::PreInc, n, src));
    auto loop = make_node(IrKind::While, src);
    loop->children.push_back(with_counter(BinOp::Lt, n, array_flat_len(type), src));
    loop->children.push_back(std::move(body));
    auto decl = make_node(IrKind::VarDecl, src);
    decl->var_ref = n;
    auto zero = make_node(IrKind::IntConst, src);
    zero->int_value = 0;
    zero->type = n->type;
    decl->children.push_back(std::move(zero));
    auto seq = make_node(IrKind::Block, src);
    seq->children.push_back(std::move(decl));
    if (IrNodePtr undo = destroy_elements_in_loop(array, type, n, 0, src)) {
        auto pad = make_node(IrKind::Block, src);
        pad->children.push_back(std::move(undo));
        auto built = make_node(IrKind::Block, src);
        built->children.push_back(std::move(loop));
        loop = guard_with_unwind_cleanup(std::move(built), std::move(pad), src);
    }
    seq->children.push_back(std::move(loop));
    return seq;
}

// Is `stmt` what `build_elements_in_loop` made?
bool Lowerer::builds_elements_in_loop(const IrNode& stmt) {
    const IrNode* s = &stmt;
    while (s->kind == IrKind::Block && !s->children.empty() && s->children[0]) s = s->children[0].get();
    return s->kind == IrKind::VarDecl && s->var_ref && s->var_ref->name == "__arr_n";
}

// #1012 — destroy every element of an ARRAY member (`T a[2]`, and the
// multi-dimensional `T a[2][3]`) in reverse index order. Returns null
// when the element type has no destructor to run, so a plain `int
// buf[8]` costs nothing. Each element gets its OWN lvalue subtree: the
// IR does not share nodes.
IrNodePtr Lowerer::emit_member_array_dtor_calls(Function& fn,
                                                Variable* this_var,
                                                Class* cls,
                                                std::size_t field_idx,
                                                Variable* progress_owner,
                                                std::size_t progress_base) {
    const Node* src = cls->ast_back;
    if (!src) src = this_var->ast_back;
    if (!src) return nullptr;
    TypePtr field_type = cls->fields[field_idx].type;
    if (!field_type || field_type->kind != TypeKind::Array) return nullptr;
    // Peel the dimensions; `dims` holds the extents outermost first.
    std::vector<std::uint32_t> dims;
    TypePtr elem = field_type;
    while (elem && elem->kind == TypeKind::Array) {
        dims.push_back(elem->array.size);
        elem = elem->array.elem;
    }
    if (!elem || elem->kind != TypeKind::Struct || !elem->class_def) {
        return nullptr;
    }
    Function* elem_dtor = find_dtor(elem->class_def);
    if (!elem_dtor) return nullptr;
    std::size_t total = 1;
    for (std::uint32_t d : dims) {
        if (d == 0) return nullptr;
        total *= static_cast<std::size_t>(d);
    }
    // #1012 round 2 — DESTRUCTION ownership is not construction
    // ownership: `struct Pair { T a[2]; }` where `T` has no default
    // ctor is brace-initialised (or filled eagerly by the storage
    // build) and still has to be destroyed, so this side must not ask
    // `array_field_lowerable`.
    // Above the unroll bound: a loop (#1161). Elements with marks of their
    // own were built one statement each, and end so.
    if (total > kArrayMemberUnrollLimit && !progress_owner) {
        const auto array = [&]() -> IrNodePtr {
            auto this_ref = make_node(IrKind::VarRef, *src);
            this_ref->var_ref = this_var;
            this_ref->type = this_var->type;
            auto deref = make_node(IrKind::UnaryOp, *src);
            deref->un_op = UnOp::Deref;
            deref->type = module_->types.struct_of(cls);
            deref->children.push_back(std::move(this_ref));
            auto fa = make_node(IrKind::FieldAccess, *src);
            fa->class_ref = cls;
            fa->field_index = static_cast<std::uint32_t>(field_idx);
            fa->type = field_type;
            fa->children.push_back(std::move(deref));
            return fa;
        };
        return destroy_elements_in_loop(array, field_type, element_counter(fn, *src), total, *src);
    }

    auto seq = make_node(IrKind::Block, *src);
    TypePtr idx_t = module_->types.int_t(::target::IntKind::Int);
    // Flat index `f` -> the nested `Subscript` chain for that element.
    auto elem_lvalue = [&](std::size_t flat) {
        return [this, src, cls, field_idx, this_var, &dims, idx_t,
                flat]() -> IrNodePtr {
            auto this_ref = make_node(IrKind::VarRef, *src);
            this_ref->var_ref = this_var;
            this_ref->type = this_var->type;
            auto deref = make_node(IrKind::UnaryOp, *src);
            deref->un_op = UnOp::Deref;
            deref->type = module_->types.struct_of(cls);
            deref->children.push_back(std::move(this_ref));
            auto cur = make_node(IrKind::FieldAccess, *src);
            cur->class_ref = cls;
            cur->field_index = static_cast<std::uint32_t>(field_idx);
            cur->type = cls->fields[field_idx].type;
            cur->children.push_back(std::move(deref));
            // Decompose `flat` into per-dimension indices, innermost
            // dimension varying fastest.
            std::size_t rest = flat;
            std::vector<std::size_t> ix(dims.size());
            for (std::size_t d = dims.size(); d > 0; --d) {
                ix[d - 1] = rest % dims[d - 1];
                rest /= dims[d - 1];
            }
            for (std::size_t d = 0; d < dims.size(); ++d) {
                TypePtr cur_t = cur->type;
                TypePtr next_t = (cur_t && cur_t->kind == TypeKind::Array)
                                     ? cur_t->array.elem : nullptr;
                auto subs = make_node(IrKind::Subscript, *src);
                subs->type = next_t;
                subs->children.push_back(std::move(cur));
                auto k = make_node(IrKind::IntConst, *src);
                k->int_value = static_cast<std::int64_t>(ix[d]);
                k->type = idx_t;
                subs->children.push_back(std::move(k));
                cur = std::move(subs);
            }
            return cur;
        };
    };
    for (std::size_t f = total; f > 0; --f) {
        auto one = build_complete_destruction(elem->class_def, elem,
                                              elem_dtor, elem_lvalue(f - 1),
                                              *src);
        // #3171 — the constructor's unwind handler destroys only the
        // elements whose construction completed (#696 marks).
        if (one && progress_owner)
            guard_ctor_progress(*one, progress_owner, progress_base + f - 1);
        if (one) seq->children.push_back(std::move(one));
    }
    if (seq->children.empty()) return nullptr;
    return seq;
}


// Locate the destructor for a class. Prefers the class's own dtor
// (user-defined or implicit-synthesised); falls back to inherited
// — but every class gets its own implicit dtor synthesised before
// this is called, so inherited fallback should never trigger.
Function* Lowerer::find_dtor(Class* cls) {
    if (!cls) return nullptr;
    for (Function* m : cls->methods) {
        if (m && m->is_destructor && m->owning_class == cls) return m;
    }
    for (Function* m : cls->methods) {
        if (m && m->is_destructor) return m;
    }
    return nullptr;
}

void Lowerer::collect_static_asserts(const Node& n, Scope* scope) {
    switch (n.kind) {
        case NodeKind::Root:
            for (const auto& c : n.children) {
                if (c) collect_static_asserts(*c, &st_.root());
            }
            return;
        case NodeKind::NamespaceBody:
            for (const auto& c : n.children) {
                if (c) collect_static_asserts(*c, scope);
            }
            return;
        case NodeKind::NamespaceDecl: {
            // Body may sit at children[0] (anonymous namespace) —
            // scan by kind.
            Scope* ns = st_.scope_for(&n);
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::NamespaceBody) {
                    collect_static_asserts(*c, ns ? ns : scope);
                }
            }
            return;
        }
        case NodeKind::DeclModifierList:
            // Recurse into the wrapped declaration — a class carrying
            // modifiers still owns its members' static_asserts.
            if (const Node* w = wrapped_decl(n)) {
                collect_static_asserts(*w, scope);
            }
            return;
        case NodeKind::ClassDecl: {
            // Member static_asserts live in the ClassBody. Lookup runs
            // in the class scope so a condition may name members
            // (`sizeof(x)`), nested types, or static constants.
            // Templates are NOT reached here: the primary template sits
            // under a TemplateDecl, which falls through to `default` —
            // its conditions are dependent and only meaningful once
            // substituted. Instantiated bodies come in via the
            // InstanceRegistry walk in `lower()`.
            Scope* cs = st_.scope_for(&n);
            for (const auto& c : n.children) {
                if (!c || c->kind != NodeKind::ClassBody) continue;
                for (const auto& bc : c->children) {
                    if (bc) collect_static_asserts(*bc, cs ? cs : scope);
                }
            }
            return;
        }
        case NodeKind::StaticAssertDecl: {
            if (n.children.empty() || !n.children[0]) return;
            StaticAssert sa;
            sa.loc = n.start_loc;
            sa.ast_back = &n;
            // Set the lookup scope so the expression's NameRefs
            // (constexpr-function calls, etc.) resolve correctly.
            Scope* saved = current_scope_;
            current_scope_ = scope;
            // #2533 — [dcl.pre]/10: the condition is contextually
            // converted to `bool` (the block-scope site, lower_stmt.cpp,
            // says the same).
            sa.cond = to_rvalue(contextual_convert(
                to_rvalue(lower_expr(*n.children[0])), BuiltinOperand::Bool,
                "static_assert condition", *n.children[0]));
            // Optional message — second child. C14 / P2741: a StringLit
            // is fast-pathed (text harvested at compile time); any other
            // expression is lowered to IR and decoded on failure.
            if (n.children.size() >= 2 && n.children[1]) {
                const Node& m = *n.children[1];
                if (m.kind == NodeKind::StringLit) {
                    sa.message = m.text;
                } else {
                    current_scope_ = scope;
                    sa.message_expr = to_rvalue(lower_expr(m));
                    if (!check_static_assert_message(sa.message_expr.get(), n))
                        sa.message_expr.reset();   // ill-formed: no message shown
                }
            }
            current_scope_ = saved;
            module_->static_asserts.push_back(std::move(sa));
            return;
        }
        default:
            return;
    }
}

// Declared in lower_internal.h.
bool is_defined_on_use(const Function* f) {
    if (!f) return false;
    if (f->implicitly_declared) return true;
    // `~Q();` without a definition here: the body, made of the members of `Q`, is for those that call it.
    if (f->is_destructor && f->ast_back && f->ast_back->kind == NodeKind::DtorDecl && !f->out_of_line_definition) return true;
    if (f->owning_class && f->ast_back
        && f->ast_back == f->owning_class->ast_back) {
        return true;                       // synthesised (implicit dtor)
    }
    return f->ast_back && (f->ast_back->is_defaulted || is_derived_comparison(*f->ast_back));
}

bool is_closure_class(const Class* c) {
    return c && c->ast_back && c->ast_back->kind == NodeKind::ClassDecl
        && c->ast_back->lambda_pointer_conversion
               != LambdaPointerConversion::NotClosure;
}
}  // namespace detail

UnitKey detail::Lowerer::unit_of_body(const Function* f) const {
    if (!f) return UnitKey::none();
    // The lambda's own `operator()` is its body; a generic lambda's
    // `operator()<int>` is a member-template instance, instantiated on
    // its own use (a call), so it is its own unit.
    if (is_closure_class(f->owning_class) && !is_instance_root(f->ast_back)) {
        return UnitKey::closure(f->owning_class);
    }
    // A member of a LOCAL class is instantiated with the function it is
    // written in. Not an implicit / defaulted special member, which is
    // defined only when odr-used wherever its class is.
    if (!is_defined_on_use(f)) {
        const UnitKey local = local_class_unit(f->owning_class, f);
        if (!local.is_none()) return local;
    }
    return UnitKey::function(f);
}

UnitKey detail::Lowerer::local_class_unit(const Class* c,
                                          const Function* self) const {
    // CWG1484: the members of a local class — bodies, default member
    // initializers, default arguments — are instantiated with the function
    // the class is written in. Its lexical scope chain reaches that
    // function's scope before any namespace or class.
    if (!c || !c->ast_back || is_closure_class(c)) return UnitKey::none();
    const Scope* s = st_.scope_for(c->ast_back);
    for (s = s ? s->parent : nullptr; s; s = s->parent) {
        if (s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global
            || s->kind == ScopeKind::Class) {
            break;
        }
        if (s->kind == ScopeKind::Function && s->ast_node) {
            for (const auto& fp : module_->functions) {
                if (fp && fp.get() != self && fp->ast_back == s->ast_node) {
                    return unit_of_body(fp.get());
                }
            }
            break;
        }
    }
    return UnitKey::none();
}

UnitKey detail::Lowerer::canonical_unit(const UnitKey& u) const {
    const Class* c = nullptr;
    if (u.kind == UnitKey::Kind::Nsdmi) c = u.as_class();
    if (u.kind == UnitKey::Kind::DefaultArg && u.as_function()) {
        c = u.as_function()->owning_class;
        // A lambda's default argument is instantiated with its body.
        if (is_closure_class(c)) return unit_of_body(u.as_function());
    }
    const UnitKey local = local_class_unit(c, nullptr);
    return local.is_none() ? u : local;
}

bool detail::Lowerer::unit_on_use(const UnitKey& u) const {
    if (u.is_none()) return false;
    switch (u.kind) {
        case UnitKey::Kind::Function:
        case UnitKey::Kind::DefaultArg: {
            return function_on_use(u.as_function());
        }
        case UnitKey::Kind::Nsdmi:
        case UnitKey::Kind::Closure:
            return from_instance(u.as_class());
        case UnitKey::Kind::Global:
            return u.as_global() && u.as_global()->definition_on_use;
        default:
            return false;
    }
}

void detail::Lowerer::collect_explicit_instantiations(const Node& region) {
    for (std::size_t i = 0; i < region.children.size(); ++i) {
        const Node* n = region.children[i].get();
        if (!n) continue;
        if (n->kind == NodeKind::NamespaceDecl || n->kind == NodeKind::NamespaceBody) {
            collect_explicit_instantiations(*n);
            continue;
        }
        // `extern template …;` is a declaration: it instantiates nothing.
        if (n->kind != NodeKind::TokenKw || n->keyword_id != KeywordId::Template
            || i + 1 >= region.children.size() || !region.children[i + 1]
            || (i > 0 && region.children[i - 1]
                && region.children[i - 1]->kind == NodeKind::TokenKw
                && region.children[i - 1]->keyword_id == KeywordId::Extern)) continue;
        const Node* decl = region.children[i + 1].get();
        const std::size_t slot = decl->kind == NodeKind::ClassDecl ? 0 : 1;
        if ((decl->kind != NodeKind::ClassDecl && decl->kind != NodeKind::FuncDecl)
            || decl->children.size() <= slot || !decl->children[slot]) continue;
        const Node& tid = *decl->children[slot];
        if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2 || !tid.children[0])
            continue;
        const Declaration* head = tid.children[0]->resolved_decl;
        if (!head && tid.children[0]->kind == NodeKind::QualifiedName
            && !tid.children[0]->children.empty() && tid.children[0]->children.back())
            head = tid.children[0]->children.back()->resolved_decl;
        std::string key;
        if (!head || !head->template_decl_node
            || !canonical::spell(tid, canonical::registry_key(module_->target.info), key))
            continue;
        // The registry files a function without its namespace and a class
        // with it.
        const Instance* inst = reg_.find_for_template(head->template_decl_node, key);
        if (!inst) {
            const std::size_t colons = key.substr(0, key.find('<')).rfind("::");
            if (colons != std::string::npos)
                inst = reg_.find_for_template(head->template_decl_node, key.substr(colons + 2));
        }
        if (!inst || !inst->tree) continue;
        std::function<void(const Node&)> mark = [&](const Node& m) {
            if (m.kind == NodeKind::FuncDef || m.kind == NodeKind::CtorDef
                || m.kind == NodeKind::DtorDef) {
                explicitly_instantiated_.insert(&m);
                return;
            }
            if (m.kind == NodeKind::TemplateDecl) return;
            for (const auto& c : m.children) if (c) mark(*c);
        };
        mark(*inst->tree);
    }
}

bool detail::Lowerer::function_on_use(const Function* f) const {
    if (!f) return false;
    if (is_defined_on_use(f)) return true;
    if (explicitly_instantiated_.count(f->ast_back)) return false;
    if (from_instance(f)) return true;
    // A member synthesised with no declaration of its own (a closure's
    // conversion function, …) is instance code with its class.
    return !f->ast_back && from_instance(f->owning_class);
}

bool detail::is_coroutine_resume_name(std::string_view name) {
    return name.size() > 9 && name.substr(0, 2) == "__"
        && name.substr(name.size() - 7) == "_resume";
}

bool detail::Lowerer::scope_origin_unproven(const Scope* s) const {
    for (; s; s = s->parent) {
        if (s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global) {
            return false;
        }
        if (from_instance(s->ast_node)) return true;
        if (s->kind == ScopeKind::Function) {
            for (const auto& f : module_->functions) {
                if (f && s->ast_node && f->ast_back == s->ast_node) {
                    return origin_unproven(f.get());
                }
            }
            return true;
        }
    }
    return true;
}

bool detail::Lowerer::origin_unproven(const Class* c) const {
    if (!c || !c->ast_back || from_instance(c) || is_closure_class(c)
        || c->leaf.substr(0, 12) == "__CoroFrame_") {
        return true;
    }
    const Scope* s = st_.scope_for(c->ast_back);
    return !s || scope_origin_unproven(s->parent);
}

bool detail::Lowerer::origin_unproven(const Function* f) const {
    if (!f || !f->ast_back || f->is_template_instance || function_on_use(f)
        || is_coroutine_resume_name(f->name)) {
        return true;
    }
    if (f->owning_class) return origin_unproven(f->owning_class);
    const Scope* s = st_.scope_for(f->ast_back);
    return !s || scope_origin_unproven(s->parent);
}

namespace {
// Is `member` declared in the class body `n` other than as a template?
bool declares_plain_member(const ::Node& n, const ::Node* member, int depth) {
    for (const auto& c : n.children) {
        if (!c || c->kind == NodeKind::TemplateDecl) continue;
        if (c.get() == member) return true;
        if (depth < 3 && declares_plain_member(*c, member, depth + 1)) return true;
    }
    return false;
}
}  // namespace

void detail::Lowerer::stamp_on_use_origin() {
    for (const auto& c : module_->classes) {
        if (!c) continue;
        c->on_use = from_instance(c.get());
        c->origin_unproven = origin_unproven(c.get());
    }
    for (const auto& f : module_->functions) {
        if (!f) continue;
        f->on_use = function_on_use(f.get());
        f->origin_unproven = origin_unproven(f.get());
        f->plain_lambda_body = is_closure_class(f->owning_class)
            && f->name == "operator()" && f->ast_back
            && declares_plain_member(*f->owning_class->ast_back, f->ast_back, 0)
            && std::all_of(f->params.begin(), f->params.end(),
                           [](const auto& p) { return p && p->type; })
            && !tree_has_dependent_name_ref(*f->ast_back);
        const UnitKey unit = unit_of_body(f.get());
        if (unit.kind == UnitKey::Kind::Function && unit.as_function() != f.get()) f->instantiated_with = unit.as_function();
    }
}

bool detail::Lowerer::from_instance(const Node* decl_ast) const {
    if (!decl_ast) return false;
    const auto& entries = reg_.entries();
    if (instance_nodes_upto_ < entries.size()) {
        // #2243 — an explicit specialisation is an ordinary definition
        // ([temp.expl.spec]): its tree, or a member it replaced, is not
        // instance code.
        const std::vector<const Node*>* skip = nullptr;
        std::function<void(const Node&)> index = [&](const Node& n) {
            if (skip) {
                for (const Node* s : *skip) if (s == &n) return;
            }
            switch (n.kind) {
                case NodeKind::FuncDef: case NodeKind::FuncDecl:
                case NodeKind::CtorDef: case NodeKind::CtorDecl:
                case NodeKind::DtorDef: case NodeKind::DtorDecl:
                case NodeKind::OutOfLineDtorDef: case NodeKind::ClassDecl:
                case NodeKind::VarDecl: case NodeKind::LambdaExpr:
                    instance_decl_nodes_.insert(&n);
                    break;
                default:
                    break;
            }
            for (const auto& c : n.children) {
                if (c) index(*c);
            }
        };
        for (; instance_nodes_upto_ < entries.size(); ++instance_nodes_upto_) {
            const auto& inst = entries[instance_nodes_upto_];
            if (inst && inst->tree && !inst->explicit_specialization) {
                skip = &inst->explicit_member_specializations;
                index(*inst->tree);
                skip = nullptr;
                const Node* root = inst->tree.get();
                instance_root_nodes_.insert(root);
                if (root->kind == NodeKind::DeclModifierList
                    && !root->children.empty() && root->children.back()) {
                    instance_root_nodes_.insert(root->children.back().get());
                }
            }
        }
    }
    return instance_decl_nodes_.count(decl_ast) != 0;
}

// c8 r4 (#1735) — THE reach walker (contract + invariant at its
// declaration, lower_internal.h). It replaced two private copies: the
// flush's `collect_callees` (children only — never `cleanup`, never a
// virtual override; round 3 made that under-reach load-bearing) and
// this file's `mark_callees` (children + cleanup).
detail::ReachWalker::ReachWalker(const Module&) {}

void detail::ReachWalker::root(Function* f) {
    if (!f || !reached_.insert(f).second) return;
    work_.push_back(f);
    // A constructor makes its class live: the object it builds is
    // destroyed and dispatched on without further `callee` edges.
    if (f->is_constructor && f->owning_class) live_class(f->owning_class);
}

void detail::ReachWalker::root_globals(const Module& m) {
    for (const auto& g : m.globals) {
        if (g && !g->definition_on_use) root_global(g.get());
    }
}

void detail::ReachWalker::root_global(const GlobalVar* g) {
    if (g && globals_.insert(g).second) global_work_.push_back(g);
}

void detail::ReachWalker::root_tree(const IrNode* n) {
    if (n) tree(*n);
}

void detail::ReachWalker::live_type(TypePtr t) {
    for (int guard = 0; t && guard < 64; ++guard) {
        if (t->kind == TypeKind::Struct) { live_class(t->class_def); return; }
        if (t->kind == TypeKind::Array) { t = t->array.elem; continue; }
        return;
    }
}

void detail::ReachWalker::live_class(const Class* c) {
    if (!c || !live_.insert(c).second) return;
    for (Function* fn : c->methods) {
        if (fn && fn->is_destructor) root(fn);
    }
    for (Function* v : c->vtable) root(v);
    // The body of a lambda is instantiated with the expression, called or not.
    for (Function* fn : c->methods) if (fn && fn->plain_lambda_body) root(fn);
    if (instantiated_only) {
        if (const auto it = frame_resume_.find(c); it != frame_resume_.end()) {
            root(it->second);
        }
    }
    // docs/design/on-use-units.md (#2241) — an INSTANCE class whose
    // constructors own its default member initializers
    // (`nsdmi_ctor_owned`) evaluates an own slot only through the
    // `NsdmiInit` of a reached constructor's prologue ([temp.inst]/3: the
    // NSDMI is instantiated only when such a ctor uses it; a member every
    // ctor mem-initialises never is). Every other class — a non-template
    // one above all, whose NSDMIs are always instantiated — has its
    // storage build evaluate them all.
    const bool via_ctor_only = c->on_use && c->nsdmi_ctor_owned;
    for (std::size_t i = 0; i < c->field_init_ir.size(); ++i) {
        const bool own = i >= c->field_origin.size() || c->field_origin[i] == c;
        if (own && via_ctor_only) continue;
        if (instantiated_only) {
            const Class* origin = own ? c : c->field_origin[i];
            if (!origin || (origin->origin_unproven && !storage_uses_nsdmis)) continue;
        }
        if (own) {
            reach_nsdmi(c, i);
        } else {
            root_tree(c->field_init_ir[i].get());
            if (i < c->field_init_cleanup.size())
                root_tree(c->field_init_cleanup[i].get());
        }
    }
    for (const Class* b : c->bases) live_class(b);
    for (const Class* vb : c->virtual_subobjects) live_class(vb);
    for (const auto& fld : c->fields) live_type(fld.type);
}

void detail::ReachWalker::reach_nsdmi(const Class* c, std::size_t slot) {
    if (!c || slot >= c->field_init_ir.size()) return;
    if (!nsdmis_.insert({c, static_cast<int>(slot)}).second) return;
    root_tree(c->field_init_ir[slot].get());
    if (slot < c->field_init_cleanup.size())
        root_tree(c->field_init_cleanup[slot].get());
}

void detail::ReachWalker::tree(const IrNode& n) {
    if (instantiated_only && n.kind == IrKind::If && n.int_value != 0) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            const bool discarded = i > 0 && i < 3 && (n.int_value >> (i - 1) & 1);
            if (n.children[i] && !discarded) tree(*n.children[i]);
        }
        for (const auto& c : n.cleanup) if (c) tree(*c);
        return;
    }
    // c8 r6: a class becomes LIVE only where an object of it is
    // CREATED (the kinds below; the by-value parameter / return edges
    // are in `run()`), never from an arbitrary node's type — an lvalue
    // `*p` / `p->m` receiver names an object some OTHER edge created,
    // and a class nothing constructs has no vtable to dispatch through
    // ([temp.inst]/11). r5's "any class-typed node" arm made a
    // pointer-only `Holder<MO>` live and emitted its virtuals'
    // deferred diagnostics on a VALID program.
    switch (n.kind) {
    case IrKind::GlobalRef:
        root_global(n.global_ref);
        break;
    case IrKind::Construct:     // a prvalue object / aggregate temporary
        live_type(n.type);
        live_class(n.class_ref);
        break;
    case IrKind::Materialize:   // a temporary's storage
    case IrKind::VarDecl:       // a local / static local / thread-local
        live_type(n.type);
        if (n.var_ref) live_type(n.var_ref->type);
        break;
    case IrKind::New:
        // A `new` expression's object: typed only through the returned
        // POINTER, and later destroyed by a `delete` that dispatches on
        // the dynamic type with no `callee` edge to that destructor.
        if (n.type && n.type->kind == TypeKind::Pointer) {
            live_type(n.type->pointee);
        }
        break;
    case IrKind::Throw:         // the exception object is a copy
        if (!n.children.empty() && n.children[0]) {
            const TypePtr t = n.children[0]->type;
            live_type(n.int_value == 1 && t ? t->pointee : t);
        }
        break;
    case IrKind::Delete:        // the destructor of the static type, whatever runs ([class.dtor]/15)
        if (n.int_value != 2 && !n.children.empty() && n.children[0] && n.children[0]->type
            && n.children[0]->type->kind == TypeKind::Pointer && n.children[0]->type->pointee
            && n.children[0]->type->pointee->kind == TypeKind::Struct && n.children[0]->type->pointee->class_def)
            for (Function* fn : n.children[0]->type->pointee->class_def->methods)
                // (`~Q();` that is defined elsewhere: what it destroys is asked for there.)
                if (fn && fn->is_destructor
                    && (!fn->ast_back || fn->ast_back->kind != NodeKind::DtorDecl || fn->ast_back->is_defaulted
                        || fn->out_of_line_definition)) root(fn);
        break;
    case IrKind::NsdmiInit:     // a ctor prologue evaluates the member's NSDMI
        reach_nsdmi(n.class_ref, n.field_index);
        break;
    default:
        break;
    }
    // A `VirtualCall`'s overriders are NOT fanned out here: the ones
    // that can run are the vtable entries of the LIVE classes derived
    // from the target's, which `live_class` roots (contract at the
    // declaration, c8 r5).
    if (n.callee) root(n.callee);
    for (const auto& c : n.children) if (c) tree(*c);
    for (const auto& c : n.cleanup)  if (c) tree(*c);
}

void detail::ReachWalker::run() {
    while (!work_.empty() || !global_work_.empty()) {
        if (!global_work_.empty()) {
            const GlobalVar* g = global_work_.back();
            global_work_.pop_back();
            live_type(g->type); // storage creation also makes destruction live
            root_tree(g->init.get());
            root_tree(g->init_cleanup.get());
            continue;
        }
        Function* f = work_.back();
        work_.pop_back();
        // Objects the reached function's own body creates: its locals.
        // NOT its by-value parameters or return type (c8 r7): a
        // function is reached here also by sitting in a live class's
        // VTABLE, and a virtual that is never called creates no
        // parameter and no return object — the CALL SITE carries those
        // creations (`pass_arg` builds a by-value argument as a
        // full-expression temporary, a Construct / Materialize the
        // caller's tree sees; a by-value return is a Construct /
        // Materialize under the callee's `Return`, seen when the callee
        // is reached by a call). Scanning the signature made a class
        // live from `virtual int accept(D<Box>)` alone.
        // A closure object is made by a lambda-expression, which `tree` meets
        // where it is not discarded.
        for (const auto& v : f->locals) {
            const Class* const c = v && v->type && v->type->kind == TypeKind::Struct ? v->type->class_def : nullptr;
            if (v && !(instantiated_only && is_closure_class(c))) live_type(v->type);
        }
        if (f->body) tree(*f->body);
        if (auto it = attached_fns_.find(f); it != attached_fns_.end()) {
            for (Function* m : it->second) root(m);
        }
        if (auto it = attached_nsdmis_.find(f); it != attached_nsdmis_.end()) {
            for (const Class* c : it->second) root_own_nsdmis(c);
        }
    }
}

// [temp.inst]/4 — a static data member of a template instance is defined, and
// so initialised at startup, when instantiated code names it. The walk is the
// narrow one: an instance member or an implicit special member nothing uses
// is not instantiated, and what only it names is not either.
static void mark_needed_static_definitions(Module& m) {
    if (std::none_of(m.globals.begin(), m.globals.end(),
                     [](const auto& g) { return g && g->definition_on_use; })) return;
    detail::ReachWalker used(m);
    used.instantiated_only = true;
    used.storage_uses_nsdmis = true;
    used.root(m.entry);
    for (const auto& f : m.functions) {
        if (!f) continue;
        if (!f->origin_unproven && !f->on_use && !detail::is_defined_on_use(f.get())) used.root(f.get());
        if (detail::is_coroutine_resume_name(f->name)) used.attach_to_frame(f.get());
    }
    for (const auto& g : m.globals)
        if (g && !g->definition_on_use && !g->declared_only) used.root_global(g.get());
    used.run();
    for (const auto& g : m.globals)
        if (g && g->definition_on_use && used.reached(g.get())) g->definition_needed = true;
}

void drop_unreferenced_instance_bodies(Module& m) {
    // ---- candidates ---------------------------------------------------
    // A body cpplet materialised eagerly for a template instance, minus
    // every family the backend can enter WITHOUT a `callee` edge in the
    // IR: a destructor (`run_complete_destruction` scans
    // `Class::methods` by kind), a virtual (`dynamic_method_lookup`
    // does the same by signature), the coroutine ramp's `__<fn>_resume`
    // and `__cpp_contracts_invoke` (found by NAME over
    // `Module::functions`), the promise's `unhandled_exception` (by
    // name over the promise class's methods) and the class allocation
    // functions `find_class_alloc_fn` looks up — every one of those
    // lookups is in cps_interp.cpp.
    //
    // …and minus any method of a POLYMORPHIC class, virtual or not:
    // `dynamic_method_lookup` matches on NAME and parameter types
    // alone (`override_match_rank` does not test `is_virtual`), so a
    // plain member of a class with a vtable can be selected at run
    // time by a virtual call whose slot did not match. That fallback
    // is the safety net under an override cpplet failed to stamp
    // `virtual`, and dropping the method it would have found would
    // turn a wrong-target call into a body-less one.
    std::unordered_set<const Class*> polymorphic;
    {
        std::function<bool(const Class*)> has_vtable = [&](const Class* c) {
            if (!c) return false;
            if (!c->vtable.empty()) return true;
            for (const Class* b : c->bases) if (has_vtable(b)) return true;
            for (const Class* vb : c->virtual_subobjects) {
                if (has_vtable(vb)) return true;
            }
            return false;
        };
        for (const auto& c : m.classes) {
            if (c && has_vtable(c.get())) polymorphic.insert(c.get());
        }
    }

    auto is_candidate = [&](const Function* f) -> bool {
        if (!f || !f->body) return false;
        if (f == m.entry) return false;
        // Instance code only (`Function::on_use`): an implicit / defaulted
        // member of a class that is NOT an instance is defined on use as
        // well, but its synthesised body is kept — the module has always
        // carried it (and the tree_ir goldens pin its shape).
        if (!f->on_use) return false;
        if (detail::is_defined_on_use(f) && f->owning_class
            && !f->owning_class->on_use) {
            return false;
        }
        if (f->is_destructor || f->is_virtual) return false;
        if (f->owning_class && polymorphic.count(f->owning_class)) return false;
        const std::string_view nm = f->name;
        // The functions reached without a `callee` edge, spelled
        // exactly: a frame's `__<fn>_resume` (`Class::coro_resume`),
        // `__cpp_contracts_invoke`, the `__cpplet_*` intrinsic stubs,
        // and the promise's `unhandled_exception`. NOT every `__…` name — `__umap_node<
        // K, V>`'s own constructor is spelled that way and is an
        // ordinary instance member.
        if (nm.size() >= 7 && nm.substr(nm.size() - 7) == "_resume") return false;
        if (nm == "__cpp_contracts_invoke") return false;
        if (nm.size() >= 8 && nm.substr(0, 8) == "__cpplet") return false;
        if (nm == "unhandled_exception") return false;
        if (nm == "operator new" || nm == "operator new[]"
            || nm == "operator delete" || nm == "operator delete[]") {
            return false;
        }
        return true;
    };

    // ---- roots --------------------------------------------------------
    detail::ReachWalker walk(m);
    // Everything that is NOT a candidate stays in the module, so its
    // body is a ROOT whether or not that function is itself live: the
    // question this pass answers is "can a body still be NAMED?", never
    // "is it reached?".
    for (const auto& f : m.functions) {
        if (f && !is_candidate(f.get())) walk.root(f.get());
        if (f && f->instantiated_with) walk.attach(f->instantiated_with, f.get());
    }
    walk.root(m.entry);
    for (const auto& c : m.classes) {
        if (!c) continue;
        for (Function* v : c->vtable) walk.root(v);      // dispatched by slot
        for (const auto& ini : c->field_init_ir) walk.root_tree(ini.get());  // NSDMI
        for (const auto& cl : c->field_init_cleanup) walk.root_tree(cl.get());
    }
    walk.root_globals(m);
    for (const auto& sa : m.static_asserts) {
        walk.root_tree(sa.cond.get());
        walk.root_tree(sa.message_expr.get());
    }
    for (const auto& sd : m.static_local_dtors)   // #2385 — a global's: with it
        if (!sd.global) walk.root_tree(sd.stmt.get());

    // ---- fixpoint -----------------------------------------------------
    walk.run();
    mark_needed_static_definitions(m);

    // ---- errors of bodies the program does not instantiate ------------
    // The walk above keeps what the executor MIGHT enter: every method of a
    // polymorphic instance, every default member initializer, the operand of
    // a discarded arm. An error that needs a proof of use is asked of a
    // narrower one: from the code that is always instantiated, through calls
    // and through the destructors and virtual functions of the classes that
    // code constructs. A body whose origin is lost (`origin_unproven`) is not
    // a root: a lambda is reached with its closure object, a coroutine's
    // resume function with its frame.
    if (!m.deferred_error_sites.empty() || !m.class_into_scalar_sites.empty()) {
        detail::ReachWalker used(m);
        used.instantiated_only = true;
        used.root(m.entry);
        for (const auto& f : m.functions) {
            if (!f) continue;
            if (!f->origin_unproven) used.root(f.get());
            if (f->instantiated_with) used.attach(f->instantiated_with, f.get());
            if (detail::is_coroutine_resume_name(f->name)) used.attach_to_frame(f.get());
        }
        for (const auto& c : m.classes) {
            if (c && !c->origin_unproven) used.root_own_nsdmis(c.get());
        }
        for (const auto& g : m.globals) {
            if (g && !g->definition_on_use && !g->declared_only
                && g->name.find('<') == std::string_view::npos) {
                used.root_global(g.get());
            }
        }
        used.run();
        // The walk above went also to the lambdas of discarded arms and to the
        // members of classes there.
        for (auto* const sites : {&m.deferred_error_sites, &m.class_into_scalar_sites})
            sites->erase(std::remove_if(sites->begin(), sites->end(),
                                        [&](const Module::UntypedSite& s) {
                                            return s.fn && !used.reached(s.fn)
                                                && (s.needs_use_proof || s.fn->plain_lambda_body
                                                    || s.fn->instantiated_with);
                                        }),
                         sites->end());
    }

    // ---- drop ---------------------------------------------------------
    // Module order is preserved for the survivors (the dump and the
    // interpreter's by-name scans both read it), and a dropped Function
    // stays ALIVE in `Module::dropped_functions`: `Class::methods` /
    // `Class::vtable` still hold raw pointers into it.
    std::vector<std::unique_ptr<Function>> kept;
    kept.reserve(m.functions.size());
    for (auto& f : m.functions) {
        if (f && !walk.reached(f.get())) {
            m.dropped_functions.push_back(std::move(f));
            continue;
        }
        kept.push_back(std::move(f));
    }
    m.functions = std::move(kept);
}

}  // namespace ir
