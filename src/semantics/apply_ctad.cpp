#include "semantics/apply_ctad.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/scope.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"

#include <cstdint>
#include <unordered_set>

namespace semantics {

namespace {

// Find the first child of `n` with the given kind.
const Node* first_child_of_kind(const Node& n, NodeKind k) {
    for (const auto& c : n.children) {
        if (c && c->kind == k) return c.get();
    }
    return nullptr;
}

// Extract the parameter's identifier NameRef. Schemas (see
// scope_builder.cpp's TemplateParamList sweep):
//   TemplateTypeParam    children[0] = NameRef name
//   TemplateNonTypeParam children[0] = Type, children[1] = NameRef name
const Node* param_name(const Node& tp) {
    if (tp.kind == NodeKind::TemplateTypeParam) {
        if (!tp.children.empty()) {
            const Node* c = tp.children[0].get();
            if (c && c->kind == NodeKind::NameRef) return c;
        }
    } else if (tp.kind == NodeKind::TemplateNonTypeParam) {
        if (tp.children.size() >= 2) {
            const Node* c = tp.children[1].get();
            if (c && c->kind == NodeKind::NameRef) return c;
        }
    }
    return nullptr;
}

// Aggregate single-array-field shape detector. Matches templates of
// shape `template<class T, ANY_NTTP N> struct C { T elems[N]; … };`.
// Returns true with `out_*` set when the shape matches.
bool match_array_shape(const Declaration& primary,
                       std::string_view& out_type_param,
                       std::string_view& out_size_param) {
    if (!primary.is_template) return false;
    const Node* td = primary.template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl) return false;
    if (td->children.size() < 2) return false;
    const Node& pl = *td->children[0];
    if (pl.kind != NodeKind::TemplateParamList) return false;
    if (pl.children.size() < 2) return false;
    const Node* p0 = pl.children[0].get();
    const Node* p1 = pl.children[1].get();
    if (!p0 || !p1) return false;
    if (p0->kind != NodeKind::TemplateTypeParam) return false;
    if (p1->kind != NodeKind::TemplateNonTypeParam) return false;
    const Node* p0n = param_name(*p0);
    const Node* p1n = param_name(*p1);
    if (!p0n || !p1n) return false;
    const Node& cls = *td->children[1];
    if (cls.kind != NodeKind::ClassDecl) return false;
    const Node* body = first_child_of_kind(cls, NodeKind::ClassBody);
    if (!body) return false;
    std::size_t field_count = 0;
    const Node* the_field = nullptr;
    for (const auto& c : body->children) {
        if (!c) continue;
        if (c->kind != NodeKind::VarDecl) continue;
        if (field_count == 0) the_field = c.get();
        ++field_count;
        if (field_count > 1) return false;
    }
    if (field_count != 1 || !the_field) return false;
    if (the_field->children.empty()) return false;
    const Node& fty = *the_field->children[0];
    if (fty.kind != NodeKind::ArrayType) return false;
    if (fty.children.size() < 2) return false;
    const Node& elem_n = *fty.children[0];
    const Node& size_n = *fty.children[1];
    if (elem_n.kind != NodeKind::NameRef) return false;
    if (size_n.kind != NodeKind::NameRef) return false;
    if (elem_n.text != p0n->text) return false;
    if (size_n.text != p1n->text) return false;
    out_type_param = p0n->text;
    out_size_param = p1n->text;
    return true;
}

// Resolve the type-slot NameRef / QualifiedName to a class
// Declaration (the primary template). Returns null when the slot
// isn't a name-shape, doesn't resolve, or resolves to a non-class.
const Declaration* resolved_class_template_primary(const Node& type_n) {
    const Declaration* d = nullptr;
    const Declaration* leaf_d = nullptr;
    if (type_n.kind == NodeKind::NameRef) {
        d = type_n.resolved_decl;
    } else if (type_n.kind == NodeKind::QualifiedName
                && !type_n.children.empty()
                && type_n.children.back()) {
        d = type_n.resolved_decl;
        leaf_d = type_n.children.back()->resolved_decl;
    } else {
        return nullptr;
    }
    // Prefer the leaf-NameRef binding when the QN-level one is missing
    // or is a non-template alias (e.g. `std::pmr::vector` using-alias).
    if (!d || !d->is_template) {
        if (leaf_d && leaf_d->is_template) d = leaf_d;
    }
    // Specialisation → walk to primary.
    if (d && d->kind == DeclKind::Type && !d->is_template
        && d->specialization_of) {
        d = d->specialization_of;
    }
    // Forward-decl / friend-class / multi-path-#include fallback: a
    // class template may have several `Declaration`s registered for
    // the same name in the same scope — e.g. an inner `friend class
    // vector;` adds a non-template entry, or a partial-spec body
    // contributes a duplicate. The resolver's pinned decl can latch
    // onto whichever one came first, and that one's `is_template`
    // flag may never have been flipped by `register_template_decl`.
    // Walk the owning scope's same-name hits and pick the first one
    // that IS marked as a class template.
    if (d && d->kind == DeclKind::Type && !d->is_template
        && d->owning_scope) {
        const auto* hits = d->owning_scope->find_direct(d->name);
        if (hits) {
            for (const Declaration* cand : *hits) {
                if (cand && cand->is_template
                    && cand->kind == DeclKind::Type) {
                    d = cand;
                    break;
                }
            }
        }
    }
    if (!d) return nullptr;
    if (d->kind != DeclKind::Type) return nullptr;
    if (!d->is_template) return nullptr;
    return d;
}

// Extract the call args from a VarDecl's init slot. Returns the
// pointer to the children-bearing node and `is_brace` true for
// brace-init shapes (InitList). Supported shapes:
//   InitList(e0, e1, …)                  — `Tmpl x{…}`
//   ParenGroup(ArgList(e0, e1, …))       — `Tmpl x(e0, e1, …)`
//   ParenExpr(e0)                        — `Tmpl x(e0)` single-arg
// Returns null for other shapes.
const Node* call_args_of_init(const Node& init_n, bool& is_brace) {
    if (init_n.kind == NodeKind::InitList) {
        is_brace = true;
        return &init_n;
    }
    if (init_n.kind == NodeKind::ParenGroup
        && !init_n.children.empty()
        && init_n.children[0]
        && init_n.children[0]->kind == NodeKind::ArgList) {
        is_brace = false;
        return init_n.children[0].get();
    }
    if (init_n.kind == NodeKind::ParenExpr
        && !init_n.children.empty()
        && init_n.children[0]) {
        is_brace = false;
        return &init_n;
    }
    return nullptr;
}

// Run one explicit `DeductionGuide` against `args_holder`'s children.
// Returns the substituted result TemplateId on success (transferring
// ownership of the deduced TemplateId AST to the caller), null on any
// shape mismatch / failed deduction.
NodePtr try_apply_guide(SymbolTable& st,
                         const Scope* scope,
                         const Node& guide,
                         const Node& args_holder) {
    if (guide.children.size() < 3) return nullptr;
    const Node& tpl_params = *guide.children[0];
    const Node& gparams = *guide.children[1];
    const Node& result_tid = *guide.children[2];
    if (tpl_params.kind != NodeKind::TemplateParamList) return nullptr;
    if (gparams.kind != NodeKind::ArgList) return nullptr;
    if (result_tid.kind != NodeKind::TemplateId) return nullptr;
    // Collect param names — used to filter what `deduce_pattern_public`
    // is allowed to bind. Skip packs for now; deducing into a pack
    // requires `SubstitutionPackMap` plumbing that the single-pattern
    // helper doesn't expose.
    std::unordered_set<std::string_view> param_names;
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        if (p->is_pack) return nullptr;  // packs unsupported here
        const Node* nm = param_name(*p);
        if (!nm) continue;
        param_names.insert(nm->text);
    }
    // Arity check.
    std::size_t arg_count = 0;
    for (const auto& c : args_holder.children) {
        if (c) ++arg_count;
    }
    std::size_t param_count = 0;
    for (const auto& p : gparams.children) {
        if (p) ++param_count;
    }
    if (arg_count != param_count) return nullptr;
    // Deduce. Each guide param is a type-shape node; pair it with
    // `infer_type(arg)` of the call-side arg.
    SubstitutionMap mapping;
    std::vector<NodePtr> owned;
    std::size_t k = 0;
    for (std::size_t i = 0; i < gparams.children.size(); ++i) {
        const Node* gparam = gparams.children[i].get();
        if (!gparam) continue;
        const Node* arg = nullptr;
        std::size_t cur = 0;
        for (const auto& c : args_holder.children) {
            if (!c) continue;
            if (cur == k) { arg = c.get(); break; }
            ++cur;
        }
        if (!arg) return nullptr;
        NodePtr arg_type = infer_type(*arg, st, scope);
        if (!arg_type) return nullptr;
        owned.push_back(std::move(arg_type));
        if (!deduce_pattern_public(*gparam, *owned.back(),
                                     param_names, mapping, owned,
                                     /*strict_partial_spec=*/false)) {
            return nullptr;
        }
        ++k;
    }
    // Substitute into the result TemplateId. The result references
    // the guide's template params; we need to mark them as
    // `is_dependent` for `substitute` to find them. The guide AST
    // already has `is_dependent` flagged on its dependent NameRefs
    // via mark_dependent_names (it walks all NameRefs whose
    // resolved_decl is a TemplateParam).
    SubstitutionResult sr = substitute(result_tid, mapping);
    if (!sr.ok || !sr.tree) return nullptr;
    return std::move(sr.tree);
}

// Constructor-derived implicit deduction guide per
// [over.match.class.deduct]/1.7. For each non-template constructor of
// the class template `primary`, the standard synthesises an implicit
// guide whose template-param list mirrors the class's, whose params
// mirror the ctor's, and whose result is `Cls<class_params…>`. Here
// we don't materialise a new AST DeductionGuide node — we run the
// deduction against the ctor's params directly and synthesise the
// resulting TemplateId.
//
// Templated ctors (`template<class It> vec(It, It)`) and ctors with
// default-arg fall-through are deferred for V1.
NodePtr try_implicit_ctor_guide(SymbolTable& st, const Scope* scope,
                                  const Declaration& primary,
                                  const Node& args_holder) {
    const Node* td = primary.template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl) return nullptr;
    if (td->children.empty()) return nullptr;
    const Node& tpl_params = *td->children[0];
    if (tpl_params.kind != NodeKind::TemplateParamList) return nullptr;
    if (tpl_params.children.empty()) return nullptr;

    // Collect class-template param names. Skip pack params for now
    // (pack deduction needs the SubstitutionPackMap overload).
    std::unordered_set<std::string_view> param_names;
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        if (p->is_pack) return nullptr;
        const Node* nm = param_name(*p);
        if (!nm) return nullptr;
        param_names.insert(nm->text);
    }

    if (!primary.introduced_scope) return nullptr;
    // For class templates, `introduced_scope` is the TemplateParams
    // scope; the class body scope is a child of it. Walk children to
    // find the actual class scope so we can look up ctors.
    Scope* class_scope = primary.introduced_scope;
    if (class_scope->kind == ScopeKind::TemplateParams) {
        Scope* found = nullptr;
        for (Scope* c : class_scope->children) {
            if (c && c->kind == ScopeKind::Class) {
                found = c;
                break;
            }
        }
        if (!found) return nullptr;
        class_scope = found;
    }
    if (class_scope->kind != ScopeKind::Class) return nullptr;
    const auto* hits = class_scope->find_direct(primary.name);
    if (!hits) return nullptr;

    std::size_t arg_count = 0;
    for (const auto& c : args_holder.children) {
        if (c) ++arg_count;
    }

    for (const Declaration* ctor_decl : *hits) {
        if (!ctor_decl || !ctor_decl->ast_node) continue;
        const Node& ctor_ast = *ctor_decl->ast_node;
        if (ctor_ast.kind != NodeKind::CtorDecl
            && ctor_ast.kind != NodeKind::CtorDef) continue;
        if (ctor_ast.children.size() < 2) continue;
        const Node& pl = *ctor_ast.children[1];
        if (pl.kind != NodeKind::ParamList) continue;

        // Templated ctors (wrapped by a `TemplateDecl` sibling)
        // would carry their own template params — the Declaration's
        // `is_template` flag flips for those. We can handle non-
        // template ctors in V1; the templated form needs combined
        // class+ctor param binding which the simple deduction path
        // doesn't expose.
        if (ctor_decl->is_template) continue;

        // Collect ctor params and arity-match.
        std::vector<const Node*> ctor_params;
        for (const auto& c : pl.children) {
            if (c && c->kind == NodeKind::ParamDecl) {
                ctor_params.push_back(c.get());
            }
        }
        if (ctor_params.size() != arg_count) continue;

        // Deduce each (ctor_param_type, infer_type(call_arg)) pair.
        SubstitutionMap mapping;
        std::vector<NodePtr> owned;
        std::size_t k = 0;
        bool ok = true;
        for (std::size_t i = 0; i < ctor_params.size(); ++i) {
            const Node* pd = ctor_params[i];
            if (!pd || pd->children.empty()) { ok = false; break; }
            const Node& param_type = *pd->children[0];
            const Node* arg = nullptr;
            std::size_t cur = 0;
            for (const auto& c : args_holder.children) {
                if (!c) continue;
                if (cur == k) { arg = c.get(); break; }
                ++cur;
            }
            if (!arg) { ok = false; break; }
            NodePtr arg_type = infer_type(*arg, st, scope);
            if (!arg_type) { ok = false; break; }
            owned.push_back(std::move(arg_type));
            if (!deduce_pattern_public(param_type, *owned.back(),
                                          param_names, mapping, owned,
                                          /*strict_partial_spec=*/false)) {
                ok = false;
                break;
            }
            ++k;
        }
        if (!ok) continue;
        // Every class template param must have been bound — otherwise
        // we'd build `Cls<unbound, …>` which the instantiator can't
        // materialise.
        bool all_bound = true;
        for (auto nm : param_names) {
            if (!mapping.count(nm)) { all_bound = false; break; }
        }
        if (!all_bound) continue;

        // Synthesise the result TemplateId: `Cls<param1, param2, …>`
        // with each param NameRef marked `is_dependent` so substitute
        // picks it up; then substitute the mapping to flatten to
        // concrete args.
        auto raw_args = std::make_unique<Node>();
        raw_args->kind = NodeKind::TemplateArgList;
        for (const auto& p : tpl_params.children) {
            if (!p) continue;
            const Node* nm = param_name(*p);
            if (!nm) continue;
            auto nr = std::make_unique<Node>();
            nr->kind = NodeKind::NameRef;
            nr->text = nm->text;
            nr->is_dependent = true;
            raw_args->children.push_back(std::move(nr));
        }
        SubstitutionResult sr = substitute(*raw_args, mapping);
        if (!sr.ok || !sr.tree) continue;

        auto head = std::make_unique<Node>();
        head->kind = NodeKind::NameRef;
        head->text = primary.name;
        head->resolved_decl = const_cast<Declaration*>(&primary);

        auto tid = std::make_unique<Node>();
        tid->kind = NodeKind::TemplateId;
        tid->children.push_back(std::move(head));
        tid->children.push_back(std::move(sr.tree));
        return tid;
    }
    return nullptr;
}

// Aggregate-deduction candidate per [over.match.class.deduct]/1.8.
// For an aggregate class template with public data members, treat
// each member's type as a positional "param" and match against the
// call args. Generalises the previous `T[N]`-only fallback to any
// per-field shape.
//
// Limitations carried over from V1: pack data members and member
// types involving NTTP arithmetic are still rejected.
NodePtr try_implicit_aggregate_guide(SymbolTable& st, const Scope* scope,
                                      const Declaration& primary,
                                      const Node& args_holder) {
    const Node* td = primary.template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl) return nullptr;
    if (td->children.size() < 2) return nullptr;
    const Node& tpl_params = *td->children[0];
    if (tpl_params.kind != NodeKind::TemplateParamList) return nullptr;
    if (tpl_params.children.empty()) return nullptr;

    std::unordered_set<std::string_view> param_names;
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        if (p->is_pack) return nullptr;
        const Node* nm = param_name(*p);
        if (!nm) return nullptr;
        param_names.insert(nm->text);
    }

    const Node& cls = *td->children[1];
    if (cls.kind != NodeKind::ClassDecl) return nullptr;
    const Node* body = first_child_of_kind(cls, NodeKind::ClassBody);
    if (!body) return nullptr;

    // Collect own data fields (VarDecls). Skip nested ClassDecls,
    // function decls/defs, ctor/dtor decls, type aliases, etc.
    // Designated-init args bind by member name, so we'd need a
    // different path; reject for now.
    std::vector<const Node*> field_types;
    for (const auto& c : body->children) {
        if (!c) continue;
        if (c->kind != NodeKind::VarDecl) continue;
        if (c->children.empty()) continue;
        field_types.push_back(c->children[0].get());
    }
    if (field_types.empty()) return nullptr;

    std::size_t arg_count = 0;
    for (const auto& c : args_holder.children) {
        if (c) ++arg_count;
    }
    if (arg_count != field_types.size()) return nullptr;
    for (const auto& c : args_holder.children) {
        if (c && c->kind == NodeKind::DesignatedInit) return nullptr;
    }

    SubstitutionMap mapping;
    std::vector<NodePtr> owned;
    std::size_t k = 0;
    for (std::size_t i = 0; i < field_types.size(); ++i) {
        const Node* ft = field_types[i];
        if (!ft) return nullptr;
        const Node* arg = nullptr;
        std::size_t cur = 0;
        for (const auto& c : args_holder.children) {
            if (!c) continue;
            if (cur == k) { arg = c.get(); break; }
            ++cur;
        }
        if (!arg) return nullptr;
        NodePtr arg_type = infer_type(*arg, st, scope);
        if (!arg_type) return nullptr;
        owned.push_back(std::move(arg_type));
        if (!deduce_pattern_public(*ft, *owned.back(),
                                     param_names, mapping, owned,
                                     /*strict_partial_spec=*/false)) {
            return nullptr;
        }
        ++k;
    }
    // All class-template params must bind.
    for (auto nm : param_names) {
        if (!mapping.count(nm)) return nullptr;
    }

    auto raw_args = std::make_unique<Node>();
    raw_args->kind = NodeKind::TemplateArgList;
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        const Node* nm = param_name(*p);
        if (!nm) continue;
        auto nr = std::make_unique<Node>();
        nr->kind = NodeKind::NameRef;
        nr->text = nm->text;
        nr->is_dependent = true;
        raw_args->children.push_back(std::move(nr));
    }
    SubstitutionResult sr = substitute(*raw_args, mapping);
    if (!sr.ok || !sr.tree) return nullptr;

    auto head = std::make_unique<Node>();
    head->kind = NodeKind::NameRef;
    head->text = primary.name;
    head->resolved_decl = const_cast<Declaration*>(&primary);

    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->children.push_back(std::move(head));
    tid->children.push_back(std::move(sr.tree));
    return tid;
}

void apply_one(SymbolTable& st, Node& var_decl, const Scope* scope) {
    if (var_decl.children.size() < 3) return;
    if (!var_decl.children[0] || !var_decl.children[2]) return;
    Node& type_n = *var_decl.children[0];
    Node& init_n = *var_decl.children[2];
    bool is_brace = false;
    const Node* args_holder = call_args_of_init(init_n, is_brace);
    if (!args_holder) return;
    if (args_holder->children.empty()) return;
    const Declaration* d = resolved_class_template_primary(type_n);
    if (!d) return;

    // 1) Try explicit deduction guides.
    for (const Node* guide : d->deduction_guides) {
        if (!guide) continue;
        NodePtr deduced = try_apply_guide(st, scope, *guide, *args_holder);
        if (deduced) {
            var_decl.children[0] = std::move(deduced);
            return;
        }
    }

    // 2) Constructor-derived implicit guides per
    //    [over.match.class.deduct]/1.7 — synthesise a guide from
    //    each non-template ctor and try to deduce against the call.
    if (NodePtr deduced = try_implicit_ctor_guide(st, scope, *d,
                                                     *args_holder)) {
        var_decl.children[0] = std::move(deduced);
        return;
    }

    // 3) Aggregate-deduction candidate per
    //    [over.match.class.deduct]/1.8. Only runs for brace-init,
    //    matching the call args against the class's public data
    //    members in declaration order. Skipped when explicit guides
    //    or ctor-based implicit guides already produced a match.
    if (is_brace) {
        if (NodePtr deduced = try_implicit_aggregate_guide(
                st, scope, *d, *args_holder)) {
            var_decl.children[0] = std::move(deduced);
            return;
        }
    }

    // 3) Aggregate single-array-field fallback (covers std::array
    //    even when its explicit guide uses `1 + sizeof...(U)` which
    //    the simple deduction-substitution path above can't fold).
    if (is_brace) {
        std::string_view tparam, nparam;
        if (!match_array_shape(*d, tparam, nparam)) return;
        if (!args_holder->children[0]) return;
        NodePtr t_arg = infer_type(*args_holder->children[0], st, scope);
        if (!t_arg) return;
        auto n_arg = std::make_unique<Node>();
        n_arg->kind = NodeKind::IntegerLit;
        n_arg->int_value = static_cast<std::int64_t>(args_holder->children.size());
        n_arg->start_loc = args_holder->start_loc;
        n_arg->end_loc = args_holder->end_loc;
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        args->start_loc = type_n.start_loc;
        args->end_loc = type_n.end_loc;
        args->children.push_back(std::move(t_arg));
        args->children.push_back(std::move(n_arg));
        auto tid = std::make_unique<Node>();
        tid->kind = NodeKind::TemplateId;
        tid->start_loc = type_n.start_loc;
        tid->end_loc = type_n.end_loc;
        tid->children.push_back(deep_copy(type_n));
        tid->children.push_back(std::move(args));
        var_decl.children[0] = std::move(tid);
    }
}

void walk(SymbolTable& st, Node& n, const Scope* scope) {
    const Scope* here = scope;
    if (auto* s = st.scope_for(&n)) here = s;
    for (auto& c : n.children) {
        if (c) walk(st, *c, here);
    }
    if (n.kind == NodeKind::VarDecl) {
        apply_one(st, n, here);
    }
}

}  // namespace

void apply_ctad(SymbolTable& st, Node& root) {
    walk(st, root, nullptr);
}

}  // namespace semantics
