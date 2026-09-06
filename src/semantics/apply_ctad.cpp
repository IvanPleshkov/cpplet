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
    // If the pinned Declaration is still non-template but its AST
    // is a ClassDecl that lives inside a TemplateDecl wrapper,
    // promote it: scope_builder's `register_template_decl` may have
    // failed to flip the `is_template` flag (multi-include /
    // friend-class quirks in std headers), but the AST shape is
    // unambiguous and `template_decl_node` should still be set when
    // the binding ran on the right Declaration. Synthesise a view
    // through `template_decl_node` regardless.
    if (d && d->kind == DeclKind::Type && !d->is_template
        && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl
        && !d->template_decl_node && d->owning_scope) {
        // Search for ANY Type Declaration with the same name whose
        // `template_decl_node` IS set — that's the primary template
        // entry, even if is_template wasn't flipped.
        const auto* hits = d->owning_scope->find_direct(d->name);
        if (hits) {
            for (const Declaration* cand : *hits) {
                if (cand && cand->kind == DeclKind::Type
                    && cand->template_decl_node) {
                    d = cand;
                    break;
                }
            }
        }
    }
    if (!d) return nullptr;
    if (d->kind != DeclKind::Type) return nullptr;
    if (!d->is_template && !d->template_decl_node) return nullptr;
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

// The TYPE a guide parameter deduces against. Since #1191 the
// `DeductionGuide` node carries a `ParamList` — the very shape a
// function declaration's parameter clause folds into — so the pattern
// is the ParamDecl's first child, exactly what the function-template
// path deduces against.
const Node* guide_param_type(const Node& slot) {
    if (slot.kind != NodeKind::ParamDecl) return nullptr;
    if (slot.children.empty() || !slot.children[0]) return nullptr;
    return slot.children[0].get();
}

// Run one explicit `DeductionGuide` against `args_holder`'s children.
// Returns the substituted result TemplateId on success (transferring
// ownership of the deduced TemplateId AST to the caller), null on any
// shape mismatch / failed deduction.
//
// Pack-aware: a single pack template param + a trailing
// `PackExpansion(NameRef pack)` in the guide's ArgList absorb the
// tail of the call. After substitute, the result TemplateArgList may
// contain `BinaryOp` / `SizeofPack` shapes referencing the pack;
// `fold_template_arg_constants` (next pass) folds those to concrete
// IntegerLits.
NodePtr try_apply_guide(SymbolTable& st,
                         const Scope* scope,
                         const Node& guide,
                         const Node& args_holder) {
    if (guide.children.size() < 3) return nullptr;
    const Node& tpl_params = *guide.children[0];
    const Node& gparams = *guide.children[1];
    const Node& result_tid = *guide.children[2];
    if (tpl_params.kind != NodeKind::TemplateParamList) return nullptr;
    if (gparams.kind != NodeKind::ParamList) return nullptr;
    if (result_tid.kind != NodeKind::TemplateId) return nullptr;

    // Collect template-param names; identify the (at most one) pack
    // template param.
    std::unordered_set<std::string_view> param_names;
    std::string_view pack_param;
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        const Node* nm = param_name(*p);
        if (!nm) continue;
        if (p->is_pack) {
            if (!pack_param.empty()) return nullptr;  // multi-pack
            pack_param = nm->text;
        }
        param_names.insert(nm->text);
    }

    // Locate the pack slot in the guide's ParamList. `param-list`
    // moves the pack-ness onto the ParamDecl and unwraps the
    // `PackExpansion` type wrapper (CB-104), so the slot is a
    // `ParamDecl pack` whose type names the pack template param.
    // V1 supports it only at the trailing slot (the common shape for
    // variadic guides). Mid-list packs would need greedier matching;
    // skip.
    int pack_idx = -1;
    for (std::size_t i = 0; i < gparams.children.size(); ++i) {
        const Node* p = gparams.children[i].get();
        if (!p) continue;
        const Node* ty = guide_param_type(*p);
        if (p->is_pack && ty && ty->kind == NodeKind::NameRef
            && ty->text == pack_param) {
            pack_idx = static_cast<int>(i);
        }
    }
    if (pack_idx >= 0
        && static_cast<std::size_t>(pack_idx) + 1
            != gparams.children.size()) {
        return nullptr;  // pack must be trailing
    }

    std::size_t arg_count = 0;
    for (const auto& c : args_holder.children) {
        if (c) ++arg_count;
    }
    const bool has_pack = pack_idx >= 0;
    if (!has_pack) {
        if (arg_count != gparams.children.size()) return nullptr;
    } else {
        if (arg_count < static_cast<std::size_t>(pack_idx)) return nullptr;
    }

    SubstitutionMap mapping;
    SubstitutionPackMap pack_mapping;
    std::vector<NodePtr> owned;
    std::size_t k = 0;
    // Leading non-pack guide params.
    for (std::size_t i = 0;
         i < (has_pack
                ? static_cast<std::size_t>(pack_idx)
                : gparams.children.size()); ++i) {
        const Node* gslot = gparams.children[i].get();
        if (!gslot) continue;
        const Node* gparam = guide_param_type(*gslot);
        if (!gparam) return nullptr;
        const Node* arg = nullptr;
        std::size_t cur = 0;
        for (const auto& c : args_holder.children) {
            if (!c) continue;
            if (cur == k) { arg = c.get(); break; }
            ++cur;
        }
        if (!arg) return nullptr;
        // [temp.deduct.call]/2 — array-to-pointer decay is suppressed
        // at a REFERENCE parameter, so `"abc"` against `const C (&)[N]`
        // has type `const char[4]`, not `infer_type`'s decayed
        // `const char*`. The function-template path makes exactly this
        // adjustment before deducing (deduce.cpp
        // `adjust_arg_for_param`); a guide's parameter is the same kind
        // of parameter, so it goes through the SAME predicate instead
        // of a hand-rolled twin (#1191).
        NodePtr arg_type = undecayed_string_literal_arg(*arg, *gparam);
        if (!arg_type) arg_type = infer_type(*arg, st, scope);
        if (!arg_type) return nullptr;
        owned.push_back(std::move(arg_type));
        if (!deduce_pattern_public(*gparam, *owned.back(),
                                     param_names, mapping, owned,
                                     /*strict_partial_spec=*/false)) {
            return nullptr;
        }
        ++k;
    }
    // Pack absorbs the tail.
    if (has_pack) {
        std::vector<const Node*> pack_elements;
        std::size_t cur = 0;
        for (const auto& c : args_holder.children) {
            if (!c) continue;
            if (cur >= k) {
                NodePtr arg_type = infer_type(*c, st, scope);
                if (!arg_type) return nullptr;
                pack_elements.push_back(arg_type.get());
                owned.push_back(std::move(arg_type));
            }
            ++cur;
        }
        pack_mapping[pack_param] = std::move(pack_elements);
    }

    SubstitutionResult sr = substitute(result_tid, mapping, pack_mapping);
    if (!sr.ok || !sr.tree) return nullptr;
    return std::move(sr.tree);
}

// Constructor-derived implicit deduction guide per
// [over.match.class.deduct]/1.7. For each constructor of the class
// template `primary`, the standard synthesises an implicit guide:
//
//   Non-template ctor:
//     template<class_params…> Cls(ctor_params…) -> Cls<class_params…>
//
//   Templated ctor `template<U…> Cls(ctor_params…)`:
//     template<class_params…, U…> Cls(ctor_params…) -> Cls<class_params…>
//
// We don't materialise a new AST DeductionGuide node — we run the
// deduction against the ctor's params directly and synthesise the
// resulting TemplateId. The result references only the class
// template's params; the ctor's own params drop out after deduction.
//
// Templated ctors are viable only when every class-template param is
// deducible from the ctor's signature (e.g. `T` in `Cls(T, U)` deduces
// from the first arg). `std::vector(InputIt, InputIt)` — where `T` is
// the class param and `InputIt` is the ctor param — is NOT viable
// here because `T` never appears in the ctor signature; only an
// explicit deduction guide bridges that case.
// Build a synthetic `initializer_list<E>` Node where `E` is the type
// of the first element in a brace-init args list. Used by the
// initializer-list-ctor matching path below: per [over.match.list]/1,
// brace-init prefers a ctor taking a single `initializer_list<T>`
// param over per-element matching. We treat the braced args as one
// virtual arg of type `initializer_list<common_element_type>`. For V1
// "common element type" = `infer_type(args[0])` — heterogeneous
// braces would need [common_type] but cppref tests use homogeneous
// lists.
NodePtr synth_init_list_type(SymbolTable& st, const Scope* scope,
                               const Node& args_holder) {
    for (const auto& c : args_holder.children) {
        if (!c) continue;
        NodePtr elem_t = infer_type(*c, st, scope);
        if (!elem_t) return nullptr;
        auto head = std::make_unique<Node>();
        head->kind = NodeKind::NameRef;
        head->text = "initializer_list";
        head->is_dependent = false;
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        args->children.push_back(std::move(elem_t));
        auto tid = std::make_unique<Node>();
        tid->kind = NodeKind::TemplateId;
        tid->children.push_back(std::move(head));
        tid->children.push_back(std::move(args));
        return tid;
    }
    return nullptr;
}

NodePtr try_implicit_ctor_guide(SymbolTable& st, const Scope* scope,
                                  const Declaration& primary,
                                  const Node& args_holder,
                                  bool is_brace) {
    const Node* td = primary.template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl) return nullptr;
    if (td->children.empty()) return nullptr;
    const Node& tpl_params = *td->children[0];
    if (tpl_params.kind != NodeKind::TemplateParamList) return nullptr;
    if (tpl_params.children.empty()) return nullptr;

    // Collect class-template param names. A pack-typed param
    // (`class... Ts`) is recorded separately so the result-build
    // step can emit a `PackExpansion(NameRef Ts)` in the result
    // TemplateArgList rather than a flat NameRef. Params with
    // default-args (`template<class T, class A = allocator<T>>`)
    // are tracked but not required to bind during deduction — the
    // result builder substitutes the default if no deduced value
    // is available.
    std::unordered_set<std::string_view> class_param_names;
    std::unordered_set<std::string_view> class_param_has_default;
    std::string_view class_pack_param;  // empty when no class pack
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        const Node* nm = param_name(*p);
        if (!nm) return nullptr;
        if (p->is_pack) {
            if (!class_pack_param.empty()) return nullptr;
            class_pack_param = nm->text;
        }
        class_param_names.insert(nm->text);
        // Default-arg detection. Schemas (see scope_builder
        // TemplateParamList sweep):
        //   TemplateTypeParam    children: (NameRef) or (NameRef, default-type)
        //   TemplateNonTypeParam children: (Type, NameRef) or (Type, NameRef, default-expr)
        const std::size_t expected =
            (p->kind == NodeKind::TemplateTypeParam) ? 1 : 2;
        if (p->children.size() > expected) {
            class_param_has_default.insert(nm->text);
        }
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

    // [over.match.list]/1: for a braced-init-list the `initializer_list`
    // constructors are the ONLY candidates of the first phase of
    // list-initialization; the element-wise ctors are considered only if
    // that phase finds nothing viable. Scanning the ctor list once in
    // declaration order would let an element-wise ctor whose arity happens
    // to equal the brace element count win — and bind a defaulted class
    // param from a brace element (`V v{3,1,4}` picking
    // `V(unsigned long, const T&, const A&)` and deducing `A = int`, #710).
    // So brace-init sweeps the ctor list twice: pass 0 accepts only the
    // initializer-list shortcut below, pass 1 is the general match. Paren
    // init starts at pass 1 — there is no init-list phase for it.
    for (int pass = is_brace ? 0 : 1; pass <= 1; ++pass)
    for (const Declaration* ctor_decl : *hits) {
        if (!ctor_decl || !ctor_decl->ast_node) continue;
        const Node& ctor_ast = *ctor_decl->ast_node;
        if (ctor_ast.kind != NodeKind::CtorDecl
            && ctor_ast.kind != NodeKind::CtorDef) continue;
        if (ctor_ast.children.size() < 2) continue;
        const Node& pl = *ctor_ast.children[1];
        if (pl.kind != NodeKind::ParamList) continue;

        // For a templated ctor, collect the ctor's own param names
        // and union them into the deduction set. The result type
        // still references ONLY the class-template params; the ctor
        // params just give `deduce_pattern_public` extra bindings to
        // chew on so e.g. `template<U> W(T, U)` can match against
        // `(int, double)` and bind both T and U. After deduction we
        // only check that every CLASS param is bound.
        std::unordered_set<std::string_view> param_names = class_param_names;
        std::string_view ctor_pack_param;
        if (ctor_decl->is_template && ctor_decl->template_decl_node) {
            const Node& ctor_td = *ctor_decl->template_decl_node;
            if (!ctor_td.children.empty()
                && ctor_td.children[0]->kind == NodeKind::TemplateParamList) {
                bool multi_pack = false;
                for (const auto& p : ctor_td.children[0]->children) {
                    if (!p) continue;
                    const Node* nm = param_name(*p);
                    if (!nm) continue;
                    if (p->is_pack) {
                        if (!ctor_pack_param.empty()) { multi_pack = true; break; }
                        ctor_pack_param = nm->text;
                    }
                    param_names.insert(nm->text);
                }
                if (multi_pack) continue;
            }
        }

        // Collect ctor params; count required (no-default) ones for
        // arity matching. Params with default args may be omitted at
        // the call site.
        std::vector<const Node*> ctor_params;
        std::size_t required_param_count = 0;
        for (const auto& c : pl.children) {
            if (c && c->kind == NodeKind::ParamDecl) {
                ctor_params.push_back(c.get());
                // ParamDecl shape: (Type, NameRef?, default-Expr?).
                // Default-arg detected by a 3rd child OR by a 2nd
                // child of any kind other than NameRef (anonymous
                // param with default).
                const bool has_default =
                    c->children.size() >= 3
                    || (c->children.size() == 2
                         && c->children[1]
                         && c->children[1]->kind != NodeKind::NameRef);
                if (!has_default) ++required_param_count;
            }
        }

        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> owned;
        bool ok = false;

        // Initializer-list-ctor shortcut per [over.match.list]/1: for
        // brace-init, prefer a single-param `initializer_list<X>` ctor
        // over per-element matching. Synthesise a virtual arg of type
        // `initializer_list<infer_type(brace_args[0])>`, then deduce
        // the ctor's `initializer_list<X>` param-type against it. This
        // is the whole of pass 0 (`pass == 0` implies `is_brace`).
        if (pass == 0 && required_param_count <= 1 && !ctor_params.empty()) {
            const Node* pd0 = ctor_params[0];
            if (pd0 && !pd0->children.empty()) {
                const Node& pt = *pd0->children[0];
                // Peel `const T&` etc. — the ctor param often takes
                // `initializer_list<T>` by-value, but tolerate
                // top-level Reference / QualifiedType wrappers too.
                const Node* probe = &pt;
                while (probe
                        && (probe->kind == NodeKind::QualifiedType
                             || probe->kind == NodeKind::ReferenceType)
                        && !probe->children.empty()) {
                    probe = probe->children[0].get();
                }
                bool il_head = false;
                if (probe && probe->kind == NodeKind::TemplateId
                    && !probe->children.empty()
                    && probe->children[0]) {
                    const Node& head = *probe->children[0];
                    if (head.kind == NodeKind::NameRef
                        && head.text == "initializer_list") {
                        il_head = true;
                    } else if (head.kind == NodeKind::QualifiedName
                                && !head.children.empty()
                                && head.children.back()
                                && head.children.back()->kind == NodeKind::NameRef
                                && head.children.back()->text == "initializer_list") {
                        il_head = true;
                    }
                }
                if (il_head) {
                    NodePtr il_arg_type = synth_init_list_type(st, scope,
                                                                  args_holder);
                    if (il_arg_type) {
                        owned.push_back(std::move(il_arg_type));
                        if (deduce_pattern_public(pt, *owned.back(),
                                                     param_names, mapping,
                                                     owned,
                                                     /*strict_partial_spec=*/false)) {
                            ok = true;
                        }
                    }
                }
            }
        }

        // Pass 0 is the initializer-list phase: a ctor that isn't an
        // `initializer_list` one contributes nothing to it, and must NOT
        // fall through to the element-wise match below.
        if (!ok && pass == 0) continue;

        if (!ok) {
            // Determine if there's a pack ParamDecl. ParamDecl is
            // pack-typed when `is_pack=true`; per cpplet's parser
            // its type child is the bare param name (e.g. `Ts`).
            // Identify a pack ParamDecl. Two AST shapes:
            //   1. `Ts... vals` — ParamDecl(is_pack=true) with
            //      children (NameRef Ts, NameRef vals).
            //   2. `Ts...` (anonymous) — ParamDecl(is_pack=false)
            //      with children (PackExpansion(NameRef Ts)).
            // In both cases we want to know which class- or ctor-
            // template pack name the param matches against.
            int pack_idx = -1;
            const Node* pack_type_pattern = nullptr;
            for (std::size_t i = 0; i < ctor_params.size(); ++i) {
                const Node* pd = ctor_params[i];
                if (!pd) continue;
                if (pd->is_pack && !pd->children.empty()) {
                    pack_idx = static_cast<int>(i);
                    pack_type_pattern = pd->children[0].get();
                    break;
                }
                if (!pd->children.empty()
                    && pd->children[0]
                    && pd->children[0]->kind == NodeKind::PackExpansion
                    && !pd->children[0]->children.empty()) {
                    pack_idx = static_cast<int>(i);
                    pack_type_pattern = pd->children[0]->children[0].get();
                    break;
                }
            }
            // Arity rules:
            //   - No pack: arg_count must land between the required
            //     (no-default) param count and the total param count
            //     — a trailing `int t = 9` may be omitted at the call
            //     site, and the omitted params simply take part in no
            //     deduction (#373).
            //   - With pack: non-pack params take 1 arg each; pack
            //     absorbs whatever's left (0 or more). The leading
            //     non-pack count is `pack_idx`, trailing
            //     non-pack count is `ctor_params.size() - pack_idx - 1`.
            //     V1 doesn't yet support trailing non-pack params
            //     after a pack — bail out there.
            const bool has_pack = pack_idx >= 0;
            if (!has_pack) {
                if (arg_count > ctor_params.size()) continue;
                if (arg_count < required_param_count) continue;
            } else {
                if (static_cast<std::size_t>(pack_idx) + 1
                    != ctor_params.size()) continue;
                if (arg_count < static_cast<std::size_t>(pack_idx)) continue;
            }
            mapping.clear();
            pack_mapping.clear();
            owned.clear();
            ok = true;
            // 1. Per-arg matching for the leading non-pack params.
            std::size_t k = 0;
            for (std::size_t i = 0;
                 i < (has_pack
                        ? static_cast<std::size_t>(pack_idx)
                        : arg_count); ++i) {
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
            // 2. Pack-deduce the trailing args against the pack
            //    param's pattern. For `Ts... vals` the pattern is
            //    the bare `Ts` (per cpplet's parser); we infer each
            //    remaining arg's type and store the deep-copied
            //    type subtree in `pack_mapping[pattern_name]`.
            //    Pattern names that AREN'T already bound here are
            //    introduced — this binds both class pack params
            //    (`template<class... Ts>`) and ctor pack params.
            if (ok && has_pack && pack_type_pattern) {
                // Determine the pack-name to bind. The pattern is
                // the type subtree of the pack ParamDecl (e.g.
                // `NameRef Ts` for `Ts... vals` or `Ts` inside the
                // `PackExpansion` wrapper for anonymous `Ts...`).
                // The bound name is `Ts` itself — match against the
                // class- or ctor-pack name we collected earlier.
                std::string_view pack_name;
                if (pack_type_pattern->kind == NodeKind::NameRef) {
                    pack_name = pack_type_pattern->text;
                }
                // Validate the name matches a known pack template
                // param. If not, this guide isn't a simple pack
                // shape we can model.
                if (pack_name.empty()
                    || (pack_name != class_pack_param
                         && pack_name != ctor_pack_param)) {
                    ok = false;
                } else {
                    std::vector<const Node*> pack_elements;
                    std::size_t cur = 0;
                    for (const auto& c : args_holder.children) {
                        if (!c) continue;
                        if (cur >= k) {
                            NodePtr arg_type =
                                infer_type(*c, st, scope);
                            if (!arg_type) { ok = false; break; }
                            pack_elements.push_back(arg_type.get());
                            owned.push_back(std::move(arg_type));
                        }
                        ++cur;
                    }
                    if (ok) {
                        pack_mapping[pack_name] = std::move(pack_elements);
                    }
                }
            }
        }
        if (!ok) continue;
        // Every CLASS-template param must have been bound — the ctor's
        // own params can stay unbound (they vanish in the result
        // `Cls<class_params…>`). When a class param is unbound the
        // ctor signature didn't mention it, so this guide isn't
        // viable; skip and try the next ctor. Pack params count as
        // bound when they have a `pack_mapping` entry (possibly
        // zero-length, e.g. `Tuple{}` with the empty pack).
        bool all_bound = true;
        for (auto nm : class_param_names) {
            if (nm == class_pack_param) {
                if (!pack_mapping.count(nm)) { all_bound = false; break; }
            } else if (!mapping.count(nm)) {
                // Default-arg params don't need to be deduced — the
                // result builder will leave them as the default.
                if (class_param_has_default.count(nm)) continue;
                all_bound = false; break;
            }
        }
        if (!all_bound) continue;

        // Synthesise the result TemplateId `Cls<param1, param2, …>`.
        // Non-pack params land as `NameRef name` (substitute swaps
        // in the bound type). The single pack param becomes a
        // `PackExpansion(NameRef pack_name)`. For non-deduced
        // default-arg class params we emit the default expression
        // itself (taken from the param's TemplateParamList entry)
        // so `instantiate_all`'s `build_mapping` — which requires
        // `args.size() == params.size()` — sees a full arg list.
        // Without this `vector<int>` from CTAD against a primary
        // `template<class T, class Allocator = allocator<T>>` would
        // fail to instantiate (1 arg vs 2 params).
        auto raw_args = std::make_unique<Node>();
        raw_args->kind = NodeKind::TemplateArgList;
        for (const auto& p : tpl_params.children) {
            if (!p) continue;
            const Node* nm = param_name(*p);
            if (!nm) continue;
            if (class_param_has_default.count(nm->text)
                && !mapping.count(nm->text)
                && nm->text != class_pack_param) {
                // Emit the default-arg expression. Schemas:
                //   TemplateTypeParam children: (NameRef, default-type)
                //   TemplateNonTypeParam children: (Type, NameRef, default-expr)
                std::size_t def_idx =
                    (p->kind == NodeKind::TemplateTypeParam) ? 1 : 2;
                if (def_idx < p->children.size() && p->children[def_idx]) {
                    raw_args->children.push_back(
                        deep_copy(*p->children[def_idx]));
                }
                continue;
            }
            auto nr = std::make_unique<Node>();
            nr->kind = NodeKind::NameRef;
            nr->text = nm->text;
            nr->is_dependent = true;
            if (p->is_pack) {
                auto pe = std::make_unique<Node>();
                pe->kind = NodeKind::PackExpansion;
                pe->children.push_back(std::move(nr));
                raw_args->children.push_back(std::move(pe));
            } else {
                raw_args->children.push_back(std::move(nr));
            }
        }
        SubstitutionResult sr = substitute(*raw_args, mapping, pack_mapping);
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

// Copy deduction candidate per [over.match.class.deduct]/1.9: on top
// of the ctor-derived guides the standard synthesises
// `Cls(Cls<class_params…>) -> Cls<class_params…>`, and it beats every
// other candidate on the [over.match.best]/2.10 tie-break. So a
// single initialiser that already IS a specialisation of the class
// template copies its own type rather than nesting: `Box c(b);` with
// `b : Box<int>` is `Box<int>`, not `Box<Box<int>>` via the `Box(T)`
// ctor. The rule holds for brace-init too — `vector v{v1}` is
// `vector<int>`, NOT `vector<vector<int>>` through the
// `initializer_list` ctor (#373).
NodePtr try_copy_deduction_candidate(SymbolTable& st, const Scope* scope,
                                       const Declaration& primary,
                                       const Node& args_holder) {
    const Node* only_arg = nullptr;
    for (const auto& c : args_holder.children) {
        if (!c) continue;
        if (only_arg) return nullptr;  // more than one initialiser
        only_arg = c.get();
    }
    if (!only_arg) return nullptr;
    NodePtr arg_type = infer_type(*only_arg, st, scope);
    if (!arg_type) return nullptr;
    // `const Box<int>&` still names the same specialisation — the
    // candidate takes its parameter by value, so peel top-level cv /
    // reference wrappers before matching.
    const Node* probe = arg_type.get();
    while (probe
            && (probe->kind == NodeKind::QualifiedType
                 || probe->kind == NodeKind::ReferenceType)
            && !probe->children.empty()) {
        probe = probe->children[0].get();
    }
    if (!probe) return nullptr;
    const Node* tid = nullptr;
    if (probe->kind == NodeKind::TemplateId) {
        tid = probe;
    } else if (probe->kind == NodeKind::QualifiedName
                && !probe->children.empty()
                && probe->children.back()
                && probe->children.back()->kind == NodeKind::TemplateId) {
        tid = probe->children.back().get();
    }
    if (!tid || tid->children.size() < 2) return nullptr;
    if (!tid->children[0] || !tid->children[1]) return nullptr;
    if (tid->children[1]->kind != NodeKind::TemplateArgList) return nullptr;
    if (tid->children[1]->children.empty()) return nullptr;

    // Same class template? `infer_type` frequently hands back a
    // freshly synthesised type node whose head carries no
    // `resolved_decl`, so fall back to the template's name when the
    // head doesn't resolve at all (a head that resolves to a
    // DIFFERENT primary is a real mismatch and bails).
    const Node& head = *tid->children[0];
    const Declaration* arg_primary = resolved_class_template_primary(head);
    if (arg_primary != &primary) {
        if (arg_primary) return nullptr;
        std::string_view head_name;
        if (head.kind == NodeKind::NameRef) {
            head_name = head.text;
        } else if (head.kind == NodeKind::QualifiedName
                    && !head.children.empty()
                    && head.children.back()
                    && head.children.back()->kind == NodeKind::NameRef) {
            head_name = head.children.back()->text;
        }
        if (head_name.empty() || head_name != primary.name) return nullptr;
    }
    // A dependent argument list (inside an uninstantiated template
    // body) isn't a deduction we can commit to here.
    for (const auto& a : tid->children[1]->children) {
        if (a && a->is_dependent) return nullptr;
    }

    auto new_head = std::make_unique<Node>();
    new_head->kind = NodeKind::NameRef;
    new_head->text = primary.name;
    new_head->resolved_decl = const_cast<Declaration*>(&primary);

    auto result = std::make_unique<Node>();
    result->kind = NodeKind::TemplateId;
    result->children.push_back(std::move(new_head));
    result->children.push_back(deep_copy(*tid->children[1]));
    return result;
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

// Deduce the class-template arguments for the type-slot node `type_n`
// from the initialiser / call arguments in `args_holder`. Returns the
// deduced TemplateId on success (ownership transferred to the caller),
// null when `type_n` isn't a bare class-template name or when no
// deduction candidate matched.
NodePtr deduce_class_template_id(SymbolTable& st, const Scope* scope,
                                 const Node& type_n,
                                 const Node& args_holder, bool is_brace) {
    // CTAD fires only when the declared type omits template arguments
    // (`vector v{…}`) or supplies an empty `<>` list. If the user wrote
    // `vector<int> v{…}`, the missing trailing args are filled from the
    // primary template's defaults — not deduced from the init — so
    // bailing out here keeps the type the user wrote verbatim.
    {
        const Node* tid = nullptr;
        if (type_n.kind == NodeKind::TemplateId) {
            tid = &type_n;
        } else if (type_n.kind == NodeKind::QualifiedName
                   && !type_n.children.empty()
                   && type_n.children.back()
                   && type_n.children.back()->kind == NodeKind::TemplateId) {
            tid = type_n.children.back().get();
        }
        if (tid && tid->children.size() >= 2
            && tid->children[1]
            && tid->children[1]->kind == NodeKind::TemplateArgList
            && !tid->children[1]->children.empty()) {
            return nullptr;
        }
    }
    const Declaration* d = resolved_class_template_primary(type_n);
    if (!d) return nullptr;

    // After any deduction-guide path produces a deduced TemplateId,
    // the synthetic head NameRef may have lost the original
    // qualifier (`std::vector` → bare `vector`). Restore the
    // original qualifier shape before handing the type back to the
    // instantiator: `instantiate_all`'s class lookup uses the head
    // as-is, and a bare NameRef won't reach a primary that lives
    // in a non-current namespace. We swap in a deep-copy of the
    // original `type_n` and pin its `resolved_decl` to the same
    // primary `d`.
    auto rebind_head = [&](NodePtr& deduced) {
        if (!deduced || deduced->kind != NodeKind::TemplateId) return;
        if (deduced->children.empty()) return;
        if (type_n.kind != NodeKind::QualifiedName) return;
        deduced->children[0] = deep_copy(type_n);
        // Make sure the new head is resolvable to the primary so
        // `lower_type` / `instantiate_all` can pin it. Walk to the
        // leaf NameRef and set resolved_decl.
        Node* head = deduced->children[0].get();
        if (head->kind == NodeKind::QualifiedName
            && !head->children.empty()
            && head->children.back()
            && head->children.back()->kind == NodeKind::NameRef) {
            head->children.back()->resolved_decl =
                const_cast<Declaration*>(d);
            head->resolved_decl = const_cast<Declaration*>(d);
        }
    };

    // 0) The copy deduction candidate outranks every guide below
    //    ([over.match.best]/2.10), so try it first.
    if (NodePtr deduced = try_copy_deduction_candidate(st, scope, *d,
                                                          args_holder)) {
        rebind_head(deduced);
        return deduced;
    }

    // 1) Try explicit deduction guides.
    for (const Node* guide : d->deduction_guides) {
        if (!guide) continue;
        NodePtr deduced = try_apply_guide(st, scope, *guide, args_holder);
        if (deduced) {
            rebind_head(deduced);
            return deduced;
        }
    }

    // 2) Constructor-derived implicit guides per
    //    [over.match.class.deduct]/1.7 — synthesise a guide from
    //    each non-template ctor and try to deduce against the call.
    if (NodePtr deduced = try_implicit_ctor_guide(st, scope, *d,
                                                     args_holder,
                                                     is_brace)) {
        rebind_head(deduced);
        return deduced;
    }

    // 3) Aggregate-deduction candidate per
    //    [over.match.class.deduct]/1.8. Only runs for brace-init,
    //    matching the call args against the class's public data
    //    members in declaration order. Skipped when explicit guides
    //    or ctor-based implicit guides already produced a match.
    if (is_brace) {
        if (NodePtr deduced = try_implicit_aggregate_guide(
                st, scope, *d, args_holder)) {
            rebind_head(deduced);
            return deduced;
        }
    }

    // 3) Aggregate single-array-field fallback (covers std::array
    //    even when its explicit guide uses `1 + sizeof...(U)` which
    //    the simple deduction-substitution path above can't fold).
    if (is_brace) {
        std::string_view tparam, nparam;
        if (!match_array_shape(*d, tparam, nparam)) return nullptr;
        if (!args_holder.children[0]) return nullptr;
        NodePtr t_arg = infer_type(*args_holder.children[0], st, scope);
        if (!t_arg) return nullptr;
        auto n_arg = std::make_unique<Node>();
        n_arg->kind = NodeKind::IntegerLit;
        n_arg->int_value = static_cast<std::int64_t>(args_holder.children.size());
        n_arg->start_loc = args_holder.start_loc;
        n_arg->end_loc = args_holder.end_loc;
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
        return tid;
    }
    return nullptr;
}

void apply_one(SymbolTable& st, Node& var_decl, const Scope* scope) {
    if (var_decl.children.size() < 3) return;
    if (!var_decl.children[0] || !var_decl.children[2]) return;
    const Node& type_n = *var_decl.children[0];
    const Node& init_n = *var_decl.children[2];
    bool is_brace = false;
    const Node* args_holder = call_args_of_init(init_n, is_brace);
    if (!args_holder) return;
    if (args_holder->children.empty()) return;
    if (NodePtr deduced = deduce_class_template_id(st, scope, type_n,
                                                   *args_holder, is_brace)) {
        var_decl.children[0] = std::move(deduced);
    }
}

// A functional cast / explicit temporary spelled with a bare class
// template name — `return W(7);`, `f(W{1,2})`, `new W(7)` — is a CTAD
// context too ([dcl.type.class.deduct]/1), not just a variable
// declaration. Both shapes park the callee in child 0 and the argument
// holder (ArgList for parens, InitList for braces) in child 1, so the
// same deduction that fills a VarDecl's type slot fills the callee.
void apply_functional_cast(SymbolTable& st, Node& call, const Scope* scope) {
    if (call.children.size() < 2) return;
    if (!call.children[0] || !call.children[1]) return;
    const Node& callee = *call.children[0];
    const Node& args_holder = *call.children[1];
    bool is_brace = false;
    if (args_holder.kind == NodeKind::InitList) is_brace = true;
    else if (args_holder.kind != NodeKind::ArgList) return;
    // `W()` / `W{}` give nothing to deduce from; leave them alone.
    if (args_holder.children.empty()) return;
    if (NodePtr deduced = deduce_class_template_id(st, scope, callee,
                                                   args_holder, is_brace)) {
        call.children[0] = std::move(deduced);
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
    } else if (n.kind == NodeKind::CallExpr || n.kind == NodeKind::NewExpr) {
        apply_functional_cast(st, n, here);
    }
}

}  // namespace

void apply_ctad(SymbolTable& st, Node& root) {
    walk(st, root, nullptr);
}

}  // namespace semantics
