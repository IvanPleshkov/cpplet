#include "semantics/adl.h"
#include "semantics/ast_helpers.h"


#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <unordered_set>

namespace {

// Walk the scope chain upward until we hit a namespace-like scope.
// Returns the first Namespace / Global ancestor (inclusive of `s`
// itself). Used to map "the scope where Type X lives" to "the
// namespace that owns X".
Scope* enclosing_namespace(Scope* s) {
    for (Scope* cur = s; cur != nullptr; cur = cur->parent) {
        if (cur->kind == ScopeKind::Namespace
            || cur->kind == ScopeKind::Global) {
            return cur;
        }
    }
    return nullptr;
}

// Pull the trailing identifier out of a type-shape node. For NameRef
// it's just the text; for QualifiedName it's the last component. We
// use this name to resolve the type Declaration via ordinary lookup,
// then walk its owning_scope to find the enclosing namespace.
std::vector<std::string_view> type_lookup_path(const Node& t) {
    if (t.kind == NodeKind::NameRef) return {t.text};
    if (t.kind == NodeKind::QualifiedName) {
        std::vector<std::string_view> parts;
        parts.reserve(t.children.size());
        for (const auto& c : t.children) {
            if (c->kind != NodeKind::NameRef) return {};
            parts.push_back(c->text);
        }
        return parts;
    }
    if (t.kind == NodeKind::TemplateId && !t.children.empty()) {
        // `vector<int>` → use the template's name to find the
        // template declaration's namespace.
        return type_lookup_path(*t.children[0]);
    }
    return {};
}

// Add `s` to `out` if absent. Cheap O(n) check — the set is small
// in practice (rarely >2 namespaces per call site).
void add_unique(Scope* s, std::vector<Scope*>& out) {
    if (!s) return;
    for (Scope* existing : out) {
        if (existing == s) return;
    }
    out.push_back(s);
}

// Add the associated namespaces of a type whose declaration lives in
// scope `from`: the innermost enclosing namespace, and — when that
// namespace is an INLINE namespace — its enclosing namespaces too,
// transitively up to and including the first non-inline one. Per
// [basic.lookup.argdep], a member of an inline namespace also has the
// innermost enclosing non-inline namespace among its associated
// namespaces; `find_direct` folds inline children DOWN into a parent
// but never looks UP, so without this a free function in `N` is unseen
// by ADL for a type declared in `N::V1` (inline). The bundled std uses
// inline namespaces (chrono, complex, ranges, the `literals`).
void add_associated_namespaces(Scope* from, std::vector<Scope*>& out) {
    Scope* ns = enclosing_namespace(from);
    while (ns) {
        add_unique(ns, out);
        if (!ns->is_inline_namespace) break;
        ns = enclosing_namespace(ns->parent);
    }
}

// Recurse into a type-shape node, adding associated namespaces of
// each "leaf" class / template type we find. Wrappers (pointer,
// reference, cv-qualified, array) are transparent.
//
// M8 extensions:
//   * Base-class propagation — once a class Declaration is found, its
//     transitive bases (via Declaration::bases) contribute their own
//     enclosing namespaces and their own classes (for hidden-friend
//     ADL). Recursion guarded by `seen_decls`.
//   * Template type-arg propagation — for a TemplateId leaf, after
//     handling the template's own namespace, walk the TemplateArgList
//     children and treat each type argument as another leaf type
//     (recursion goes through collect_from_type itself).
//   * Hidden-friend collection — each visited class Declaration is
//     added to `out_classes`. `adl_lookup_functions` later walks the
//     class's `hidden_friends` list when matching by name.
void collect_from_type(const Node& t,
                       SymbolTable& st,
                       const Scope* call_scope,
                       std::vector<Scope*>& out,
                       std::vector<const Declaration*>& out_classes,
                       std::unordered_set<const Declaration*>& seen_decls) {
    // Wrapper kinds: peel and recurse.
    switch (t.kind) {
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::ArrayType:
        case NodeKind::QualifiedType:
            for (const auto& c : t.children) {
                collect_from_type(*c, st, call_scope, out, out_classes, seen_decls);
            }
            return;
        case NodeKind::MemberPointerType:
            // The class and the member's type.
            for (const auto& c : t.children)
                if (c) collect_from_type(*c, st, call_scope, out, out_classes, seen_decls);
            return;
        case NodeKind::FunctionType:
            // The return type and the parameter types.
            if (!t.children.empty() && t.children[0])
                collect_from_type(*t.children[0], st, call_scope, out, out_classes, seen_decls);
            if (t.children.size() < 2 || !t.children[1]) return;
            for (const auto& p : t.children[1]->children)
                if (p && p->kind == NodeKind::ParamDecl && !p->children.empty() && p->children[0])
                    collect_from_type(*p->children[0], st, call_scope, out, out_classes, seen_decls);
            return;
        case NodeKind::BuiltinType:
        case NodeKind::DecltypeExpr:
            // Builtin types have no associated namespace. `decltype(...)`
            // would need expression-type inference; skip in MVP — the
            // outer infer_type already resolved the receiver.
            return;
        default:
            break;
    }

    // Leaf: resolve the type's name → Declaration → enclosing namespace.
    // Fast path: when the type-name carries a `resolved_decl` pinned
    // by `mark_dependent_names` (or by the lowerer's `deep_copy`
    // through `infer_type`), use it directly. The fall-back unqualified
    // `lookup()` only finds names visible in `call_scope`, which fails
    // for types declared in a different namespace.
    LookupResult res;
    auto try_resolved = [&](const Node* n) -> bool {
        if (!n) return false;
        const Declaration* d = n->resolved_decl;
        if (!d) return false;
        if (d->kind != DeclKind::Type
            && d->kind != DeclKind::TypeAlias) {
            return false;
        }
        res.candidates.push_back(const_cast<Declaration*>(d));
        return true;
    };
    bool resolved_inline = false;
    if (t.kind == NodeKind::NameRef) {
        resolved_inline = try_resolved(&t);
    } else if (t.kind == NodeKind::QualifiedName && !t.children.empty()) {
        resolved_inline = try_resolved(&t);
        if (!resolved_inline) {
            resolved_inline = try_resolved(t.children.back().get());
        }
    } else if (t.kind == NodeKind::TemplateId && !t.children.empty()) {
        // The head NameRef carries the pin in the common case;
        // the TemplateId itself carries it when the resolver
        // pinned a class-template specialization (e.g. via
        // mark_dependent_names' TemplateId-level binding) but
        // didn't propagate the pin down to the bare head NameRef.
        // CB-211: fall back to the TemplateId's own pin so an
        // `auto`-deduced VarDecl whose type slot is a TID with a
        // top-level pin still contributes its class to ADL.
        resolved_inline = try_resolved(t.children[0].get())
                          || try_resolved(&t);
    }
    if (!resolved_inline) {
        LookupRequest req;
        req.path = type_lookup_path(t);
        req.from_scope = const_cast<Scope*>(call_scope);
        req.kind = LookupKind::Ordinary;
        if (!req.path.empty()) res = lookup(st, req);
    }
    // `V<int>::It`, written before the class `V<int>` was made, has no declaration on it, and names
    // alone lead to the template at most, whose member is another class than the one of the instance. So is
    // `V<int>::It<true>`, whose template is the member of `V<int>`.
    if ((t.kind == NodeKind::QualifiedName || t.kind == NodeKind::TemplateId)
        && (!res.found_any() || scope_inside_template(res.candidates.front()->owning_scope)))
        if (const Declaration* const c = class_decl_for_type(t, st, call_scope, st.instance_registry()); c && !c->is_template) {
            res = LookupResult{};
            res.candidates.push_back(const_cast<Declaration*>(c));
        }
    if (!res.found_any() || res.is_ambiguous) return;

    // Helper: add class Declaration to out_classes (dedup'd).
    const auto add_class_unique = [&](const Declaration* d) {
        for (const Declaration* e : out_classes) {
            if (e == d) return;
        }
        out_classes.push_back(d);
    };

    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Type && d->kind != DeclKind::TypeAlias) continue;
        const Node* alias_target = d->ast_node
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        // A directly supplied member type associates its immediate owner,
        // even if an earlier argument already visited it as a base. Bases
        // do not associate their owners, so the shared recursion guard must
        // not suppress this direct-argument contribution (#2277 review).
        if (!alias_target) {
            const Scope* owner = d->owning_scope;
            while (owner && owner->kind == ScopeKind::TemplateParams) {
                owner = owner->parent;
            }
            if (owner && owner->kind == ScopeKind::Class && owner->owning_decl) {
                add_class_unique(owner->owning_decl);
            }
        }
        // `Box<int>` has the friends of `Box<int>`, not those of `Box<Box<int>>`.
        const Declaration* exact = nullptr;
        if (!alias_target && d->is_template && t.kind == NodeKind::TemplateId) {
            const Declaration* const c = class_decl_for_type(t, st, call_scope, st.instance_registry());
            const auto& instances = st.instances_of(d);
            if (c && !c->hidden_friends.empty()
                && std::find(instances.begin(), instances.end(), c) != instances.end()) {
                exact = c;
                add_class_unique(c);
            }
        }
        if (!seen_decls.insert(d).second) continue;
        // Aliases name the target's associated entities; the alias's own
        // namespace/class does not participate ([basic.lookup.argdep]).
        // Share the target accessor for `using` and `typedef` (#2256).
        if (alias_target) {
            NodePtr reduced;
            collect_from_type(reduced_alias_with_arguments(*alias_target, st, reduced), st, d->owning_scope,
                              out, out_classes, seen_decls);
            continue;
        }
        if (d->owning_scope) {
            add_associated_namespaces(d->owning_scope, out);
        }
        // CB-211: when `d` is a class TEMPLATE primary AND it has
        // implicit instances with hidden_friends, contribute the
        // INSTANCES' substituted friend signatures and skip the
        // primary's dependent ones. The picker can't deduce a
        // CLASS template param from a function-call arg, so the
        // primary's `operator==(const Cls&, const Cls&)` (with
        // `Cls` still referring to the primary's injected-class
        // name) would either fail deduction silently OR tie with
        // the instance's substituted overload and the picker's
        // arbitrary tie-break wins. Falls back to the primary's
        // own hidden_friends when no instance has any (matches
        // the pre-CB-211 behaviour for non-template classes).
        bool any_instance_friends = exact != nullptr;
        for (Declaration* inst : st.instances_of(d)) {
            if (exact) break;
            if (!inst) continue;
            if (!seen_decls.insert(inst).second) continue;
            if (!inst->hidden_friends.empty()) {
                add_class_unique(inst);
                any_instance_friends = true;
            }
        }
        if (!any_instance_friends && !d->hidden_friends.empty()) {
            add_class_unique(d);
        }
        // Base-class propagation.
        auto contribute_base = [&](Declaration* b) {
            // CB-211: prefer the base's instance friends over the
            // primary's dependent ones when both exist, same
            // rationale as the top-level walk above.
            bool any_inst_friends = false;
            for (Declaration* inst : st.instances_of(b)) {
                if (!inst) continue;
                if (!seen_decls.insert(inst).second) continue;
                if (!inst->hidden_friends.empty()) {
                    add_class_unique(inst);
                    any_inst_friends = true;
                }
            }
            if (!any_inst_friends && !b->hidden_friends.empty()) {
                add_class_unique(b);
            }
        };
        for (Declaration* base : d->bases) {
            if (!base) continue;
            if (!seen_decls.insert(base).second) continue;
            if (base->owning_scope) {
                add_unique(enclosing_namespace(base->owning_scope), out);
            }
            contribute_base(base);
            // Indirect bases: BFS-walk via the same path. Push them
            // through a synthetic "name" path is unnecessary — we
            // already have the Declaration; just keep walking.
            std::vector<Declaration*> queue(base->bases.begin(), base->bases.end());
            while (!queue.empty()) {
                Declaration* b2 = queue.back();
                queue.pop_back();
                if (!b2 || !seen_decls.insert(b2).second) continue;
                if (b2->owning_scope) {
                    add_unique(enclosing_namespace(b2->owning_scope), out);
                }
                contribute_base(b2);
                for (Declaration* bb : b2->bases) queue.push_back(bb);
            }
        }
    }

    // Template-type-arg propagation. For `Container<T>`, walk the
    // TemplateArgList and treat each type-shaped argument as an
    // additional associated source. Non-type args (NTTPs) and packs
    // contribute nothing.
    if (t.kind == NodeKind::TemplateId && t.children.size() >= 2) {
        const Node& args = *t.children[1];
        if (args.kind == NodeKind::TemplateArgList) {
            for (const auto& a : args.children) {
                if (a) collect_from_type(*a, st, call_scope, out, out_classes, seen_decls);
            }
        }
    }
}

}  // namespace

bool names_alias_with_arguments(const Node& t) {
    const Node* n = &t;
    while ((n->kind == NodeKind::PointerType || n->kind == NodeKind::ReferenceType
            || n->kind == NodeKind::ArrayType || n->kind == NodeKind::QualifiedType)
           && !n->children.empty() && n->children[0]) {
        n = n->children[0].get();
    }
    if (n->kind == NodeKind::QualifiedName) {
        return std::any_of(n->children.begin(), n->children.end(), [](const NodePtr& c) {
            return c && c->kind == NodeKind::TemplateId;
        });
    }
    if (n->kind != NodeKind::TemplateId || n->children.empty() || !n->children[0]) return false;
    const Node* head = n->children[0].get();
    const Declaration* d = head->resolved_decl;
    if (!d && head->kind == NodeKind::QualifiedName && !head->children.empty()
        && head->children.back()) {
        d = head->children.back()->resolved_decl;
    }
    if (!d || !d->ast_node) return false;
    const Node* decl = d->ast_node;
    if (decl->kind == NodeKind::TemplateDecl && !decl->children.empty() && decl->children.back()) {
        decl = decl->children.back().get();
    }
    return decl->kind == NodeKind::UsingAliasDecl;
}

// An argument that names functions brings in what the parameter types and the return types of all of them do, and the
// template arguments that are written ([basic.lookup.argdep]/3, /4). A template parameter brings in nothing.
static void collect_from_functions(const Node& arg, SymbolTable& st, const Scope* call_scope, AdlAssociated& out,
                                   std::unordered_set<const Declaration*>& seen_decls) {
    std::vector<const Declaration*> functions;
    if (!names_overload_set(arg, st, call_scope, nullptr, &functions)) return;
    for (const Declaration* const d : functions) {
        const Node* const f = d->template_decl_node ? template_wrapped_decl(*d->template_decl_node) : d->ast_node;
        if (!f || (f->kind != NodeKind::FuncDef && f->kind != NodeKind::FuncDecl)) continue;
        const Scope* const written = d->template_decl_node ? st.scope_for(d->template_decl_node) : nullptr;
        const Scope* const in = written ? written : d->owning_scope;
        if (!f->children.empty() && f->children[0])
            collect_from_type(*f->children[0], st, in, out.namespaces, out.classes, seen_decls);
        if (f->children.size() < 3 || !f->children[2]) continue;
        for (const NodePtr& p : f->children[2]->children)
            if (p && p->kind == NodeKind::ParamDecl && !p->children.empty() && p->children[0])
                collect_from_type(*p->children[0], st, in, out.namespaces, out.classes, seen_decls);
    }
    const Node* id = ast_helpers::peel_parens(&arg);
    if (id && id->kind == NodeKind::UnaryOp && !id->children.empty()) id = ast_helpers::peel_parens(id->children[0].get());
    if (!id || id->kind != NodeKind::TemplateId || id->children.size() < 2 || !id->children[1]) return;
    for (const NodePtr& a : id->children[1]->children)
        if (a) collect_from_type(*a, st, call_scope, out.namespaces, out.classes, seen_decls);
}

AdlAssociated associated_entities(
    const std::vector<const Node*>& args,
    SymbolTable& st,
    const Scope* call_scope,
    const InstanceRegistry* registry) {
    AdlAssociated out;
    std::unordered_set<const Declaration*> seen_decls;
    for (const Node* arg : args) {
        if (!arg) continue;
        NodePtr hold;  // time7 — through the operator site's memo
        const Node* ty = infer_type_memo(*arg, st, call_scope, registry,
                                         hold);
        if (!ty || ty->kind == NodeKind::FunctionType || ty->kind == NodeKind::PointerType)
            collect_from_functions(*arg, st, call_scope, out, seen_decls);
        if (!ty) continue;
        NodePtr reduced;
        collect_from_type(reduced_alias_with_arguments(*ty, st, reduced), st, call_scope,
                           out.namespaces, out.classes, seen_decls);
    }
    return out;
}

std::vector<Scope*> associated_namespaces(
    const std::vector<const Node*>& args,
    SymbolTable& st,
    const Scope* call_scope) {
    return associated_entities(args, st, call_scope).namespaces;
}

// The translation unit whose declarations a call in `asker` sees, 0 for those of all.
static std::uint32_t unit_that_sees(const Scope* asker, std::uint32_t unit) {
    if (asker && asker->tu_index) unit = asker->tu_index;
    for (const Scope* s = asker; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
        if (s->is_shared_instance) return 0;
    return unit;
}

std::vector<const Declaration*> adl_lookup_functions(
    std::string_view name,
    const std::vector<Scope*>& namespaces,
    const std::vector<const Declaration*>& associated_classes,
    const Scope* asker, std::uint32_t unit) {
    unit = unit_that_sees(asker, unit);
    std::vector<const Declaration*> out;
    std::unordered_set<const Node*> seen;
    const auto add_one = [&](Declaration* d) {
        if (!d || d->kind != DeclKind::Function) return;
        // Dedupe by ast_node: ordinary lookup and ADL may surface
        // the same Declaration when the call site is itself inside
        // the namespace that owns the argument's type, and an
        // associated class's hidden_friend may also be reachable
        // via a base class's contribution.
        if (d->ast_node && !seen.insert(d->ast_node).second) return;
        out.push_back(d);
    };
    for (Scope* ns : namespaces) {
        if (!ns) continue;
        const auto* hit = ns->find_direct(name);
        if (!hit) continue;
        for (Declaration* d : *hit)
            if (visible_in_tu(d, unit)) add_one(d);
    }
    for (const Declaration* cls : associated_classes) {
        if (!cls) continue;
        for (Declaration* friend_d : cls->hidden_friends) {
            if (!friend_d) continue;
            if (friend_d->name == name) add_one(friend_d);
        }
    }
    return out;
}
