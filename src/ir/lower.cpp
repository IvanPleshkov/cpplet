#include "ir/lower.h"

#include "diagnostics/diagnostics.h"
#include "ir/ir.h"
#include "parser/ast.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/resolver.h"
#include "semantics/scope.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"

#include <cstdint>
#include <functional>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

// Lowerer — AST -> Tree IR.
//
// Phase 3: free functions / scalar types / control flow / direct calls.
// Phase 5: classes / inheritance (single + multi + diamond, non-virtual) /
//          methods (implicit `this` synthesised) / field & method
//          member access / aggregate-init constructors.
//
// Layout philosophy: ir::Class::fields is flattened in C++ declaration
// order (each direct base's flattened fields first, then own).
// Diamond non-virtual inheritance therefore deliberately produces two
// physical copies of a shared ancestor — matching the spec for
// non-`virtual` bases.
//
// Anything outside this surface → `IrKind::Placeholder` (carries reason
// + source loc). Backends fail gracefully when execution reaches one,
// so lowering can grow coverage feature-by-feature.

namespace ir {

namespace {

// True if any descendant NameRef carries `is_dependent`. Used by the
// class-scope alias-chase gate in `lower_type`: primary-template
// bodies (`using reference = T&;`) carry a dependent `T`; the
// substituted instance carries the concrete leaf (`int`) so the
// chase is safe.
bool tree_has_dependent_name_ref(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        // The cached `is_dependent` flag survives substitute() verbatim,
        // so a NameRef substituted into an INSTANCE from a primary's
        // dependent body still reports `is_dependent=true` even though
        // its `resolved_decl` now pins it to a concrete entity (e.g.
        // `using value_type = C;` becomes `using value_type = char;`
        // in `V<char>` — the inner `value_type` NameRef in
        // `using const_pointer = const value_type*;` keeps the stale
        // flag but resolves to the instance's concrete alias). When a
        // `resolved_decl` is available, trust it: only a
        // `TemplateParam` reference is genuinely dependent at lowering
        // time. Fall back to the flag for pre-resolution scans.
        if (n.resolved_decl) {
            return n.resolved_decl->kind == DeclKind::TemplateParam;
        }
        if (n.is_dependent) return true;
    }
    for (const auto& c : n.children) {
        if (c && tree_has_dependent_name_ref(*c)) return true;
    }
    return false;
}

bool is_lvalue_kind(IrKind k) {
    switch (k) {
        case IrKind::VarRef:
        case IrKind::GlobalRef:
        case IrKind::FieldAccess:
        case IrKind::Subscript:
        case IrKind::Materialize:
            return true;
        default:
            return false;
    }
}

class Lowerer {
public:
    Lowerer(SymbolTable& st, Diagnostics& diag, InstanceRegistry& reg)
        : st_(st), diag_(diag), reg_(reg) {}

    std::unique_ptr<Module> lower(const Node& root) {
        module_ = std::make_unique<Module>();
        // Three sweeps over the AST plus a body sweep:
        //   A1: create empty ir::Class for every ClassDecl
        //   A2: resolve `bases` (now that every class is known)
        //   A3: flatten fields & methods (own + inherited)
        //   B:  collect free functions + methods into Functions
        //   C:  lower function bodies
        collect_classes(root);
        // Template instances live in the InstanceRegistry, not under
        // root. Walk their substituted subtrees so generated
        // ClassDecls / FuncDefs get IR alongside source-level ones.
        for (const auto& inst : reg_.entries()) {
            if (inst && !inst->pruned && inst->tree) {
                collect_classes(*inst->tree);
            }
        }
        resolve_class_bases();
        flatten_class_fields(root);
        collect_functions(root);
        for (const auto& inst : reg_.entries()) {
            if (!inst || inst->pruned || !inst->tree) continue;
            // Member-template-of-class-template instance: when the
            // resolver routed instantiation through
            // `instantiate_on_demand(..., outer_class_inst=...)`,
            // the instance's `decl->owning_scope` points at the
            // substituted class instance's scope. Walk through to
            // the IR Class so the new method gets `owning_class`
            // + a `this` param.
            // Static member templates (e.g. `allocator_traits::
            // construct<T, Args...>`) stay free-function-shaped at
            // IR time — no `this` param. Non-static member templates
            // (e.g. `vector<P>::emplace_back<int, int>`) become real
            // methods of the substituted outer class.
            Class* inst_owning = nullptr;
            const bool inst_is_static_member =
                inst->decl
                && inst->decl->specialization_of
                && inst->decl->specialization_of->is_static_member;
            if (!inst_is_static_member
                && inst->decl && inst->decl->owning_scope
                && inst->decl->owning_scope->kind == ScopeKind::Class
                && inst->decl->owning_scope->owning_decl
                && inst->decl->owning_scope->owning_decl->ast_node) {
                auto it = class_ast_to_ir_.find(
                    inst->decl->owning_scope->owning_decl->ast_node);
                if (it != class_ast_to_ir_.end()) {
                    inst_owning = it->second;
                }
            }
            if (inst_owning
                && (inst->tree->kind == NodeKind::FuncDef
                    || inst->tree->kind == NodeKind::FuncDecl)) {
                collect_one_function(*inst->tree, inst_owning, {});
            } else if (inst_owning
                && inst->tree->kind == NodeKind::DeclModifierList) {
                if (const Node* w = wrapped_decl(*inst->tree)) {
                    if (w->kind == NodeKind::FuncDef
                        || w->kind == NodeKind::FuncDecl) {
                        DeclMods mods = collect_mods(*inst->tree);
                        collect_one_function(*w, inst_owning, mods);
                        continue;
                    }
                }
                collect_functions(*inst->tree);
            } else {
                collect_functions(*inst->tree);
            }
        }
        register_cpplet_intrinsic_stubs();   // B3 Tier 2c — synth stub
                                              // Function* for each
                                              // __cpplet_coro_* builtin
                                              // so the tree-interp can
                                              // intercept by Function name.
        synthesize_implicit_destructors();  // every class gets one;
                                            // must run AFTER user dtors
                                            // are collected and BEFORE
                                            // method/vtable flattening
                                            // so derived classes inherit
                                            // the synthetic dtor too.
        flatten_class_methods();   // inherits methods from bases — must
                                   // run AFTER collect_functions
        build_vtables();           // depends on every class's methods
                                   // being known and on `is_virtual`
                                   // already propagated to Function
        collect_globals(root);                 // namespace-scope VarDecls
                                               // → `module_->globals`; lets
                                               // `lower_name_ref` /
                                               // `lower_qualified_name`
                                               // emit `GlobalRef` for
                                               // user-level globals like
                                               // `std::cout`.
        lower_bodies();
        lower_global_initializers();           // lower each global's init
                                               // AFTER bodies so an init
                                               // that calls a function
                                               // resolves cleanly.
        lower_member_initializers();           // lowers `int x = 5;` /
                                               // `int z{42};` member
                                               // defaults captured at
                                               // flatten time so the
                                               // interpreter can apply
                                               // them when constructing
                                               // fresh class Values.
        append_member_destruction_to_dtors();  // walks every dtor body
                                               // and appends per-field
                                               // dtor calls (in reverse
                                               // declaration order).
                                               // Runs after body lowering
                                               // so user-written `return`
                                               // statements have already
                                               // been wired with their
                                               // local-cleanup tails.
        // Static asserts last: their conditions may reference
        // functions / classes the earlier phases just populated.
        collect_static_asserts(root, &st_.root());
        for (const auto& f : module_->functions) {
            if (f && f->name == "main" && !f->owning_class) {
                module_->entry = f.get();
                break;
            }
        }
        return std::move(module_);
    }

private:
    // =========================================================================
    // Phase A — classes
    // =========================================================================

    void collect_classes(const Node& n) {
        switch (n.kind) {
            case NodeKind::Root:
            case NodeKind::NamespaceBody:
                for (const auto& c : n.children) {
                    if (c) collect_classes(*c);
                }
                return;
            case NodeKind::NamespaceDecl:
                if (n.children.size() >= 2 && n.children[1]) {
                    collect_classes(*n.children[1]);
                }
                return;
            case NodeKind::DeclModifierList:
                // Recurse into the wrapped declaration. The wrapped
                // Decl is the last non-TokenKw child.
                if (const Node* w = wrapped_decl(n)) collect_classes(*w);
                return;
            case NodeKind::ClassDecl: {
                if (n.children.empty()) return;
                const Node& name_n = *n.children[0];
                if (name_n.kind != NodeKind::NameRef) return;
                auto cls = std::make_unique<Class>();
                cls->name = name_n.text;
                cls->start_loc = n.start_loc;
                cls->ast_back = &n;
                class_ast_to_ir_[&n] = cls.get();
                module_->classes.push_back(std::move(cls));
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
                return;
            }
            case NodeKind::FuncDef: {
                // Recurse into the body so post-instantiation synth
                // classes (e.g. per-instance pack-capture closures
                // dropped into the function body by
                // `synthesize_pack_capture_closures`) get collected
                // alongside source-level ones.
                if (n.children.size() >= 4 && n.children.back()) {
                    collect_classes(*n.children.back());
                }
                return;
            }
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

    void resolve_class_bases() {
        for (const auto& cls : module_->classes) {
            if (!cls) continue;
            const Node& cd = *cls->ast_back;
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
        }
    }

    void resolve_one_base(Class& cls, const Node& base_spec) {
        if (base_spec.children.empty()) return;
        const Node& name = *base_spec.children[0];
        const bool is_virtual = base_spec.int_value != 0;
        const Declaration* d = resolve_class_decl(name);
        if (!d || !d->ast_node) {
            cls.bases.push_back(nullptr);
            cls.base_is_virtual.push_back(is_virtual);
            return;
        }
        auto it = class_ast_to_ir_.find(d->ast_node);
        cls.bases.push_back(it != class_ast_to_ir_.end() ? it->second : nullptr);
        cls.base_is_virtual.push_back(is_virtual);
    }

    void flatten_class_fields(const Node& /*root*/) {
        for (const auto& cls : module_->classes) {
            if (!cls) continue;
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
            }
            const Node* body = find_classbody(*cls->ast_back);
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
                for (const auto& c : body->children) {
                    if (!c) continue;
                    if (is_data_member_decl(*c)) {
                        if (c->children.size() < 2) continue;
                        Field f;
                        f.name = c->children[1]->text;
                        f.type = lower_type(*c->children[0]);
                        f.start_loc = c->start_loc;
                        cls->nv_fields.push_back(std::move(f));
                        cls->nv_field_origin.push_back(cls.get());
                        // Capture the optional default-member
                        // initializer (`= 5;` / `{42};`) — sits at
                        // children[2] when present. Lowered later in
                        // `lower_member_initializers`.
                        const Node* init_ast = nullptr;
                        if (c->children.size() >= 3 && c->children[2]) {
                            init_ast = c->children[2].get();
                        }
                        cls->nv_field_init_ast.push_back(init_ast);
                    }
                }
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
            }
            for (std::size_t k = 0; k < cls->nv_fields.size(); ++k) {
                cls->fields.push_back(cls->nv_fields[k]);
                cls->field_origin.push_back(cls->nv_field_origin[k]);
                cls->field_init_ast.push_back(cls->nv_field_init_ast[k]);
            }
            cls->field_init_ir.resize(cls->fields.size());
        }
    }

    void flatten_class_methods() {
        // For each class, prepend inherited methods (in base declaration
        // order). Own methods were already appended by collect_functions
        // during Phase B — we insert at the front so the order remains
        // bases-first / own-last, matching the field layout convention.
        // Methods reached through a virtual base appear only once even
        // if multiple paths inherit them (Function* identity dedup),
        // mirroring the field-flattening rule for virtual subobjects.
        for (const auto& cls : module_->classes) {
            if (!cls) continue;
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

    // Two virtuals match for "override" purposes if they share a
    // name, take the same param-type sequence (excluding the
    // implicit `this`, which is `Base*` vs `Derived*`), and have the
    // same return type. Covariant returns and `const` qualifiers are
    // ignored for V1 — extend when a real program needs them.
    static bool matches_override(Function* base, Function* derived) {
        if (!base || !derived) return false;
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
        if (base->return_type != derived->return_type) return false;
        return true;
    }

    // Build each class's vtable. Classes are iterated in module order;
    // bases appear before derived (collect_classes preserves source
    // order, and C++ forbids inheriting from a not-yet-defined class),
    // so a class's bases are guaranteed to have their vtables ready
    // when we get to it. For multi-inheritance with virtuals we
    // append every base's vtable in BaseSpec order — slot dispatch
    // through the first base stays correct; dispatch through later
    // bases would need multi-vtable + this-pointer adjustment and
    // sits with Phase 5e.
    void build_vtables() {
        for (const auto& cls : module_->classes) {
            if (!cls) continue;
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
                if (!m || m->owning_class != cls.get()) continue;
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
        }
    }

    static bool is_data_member_decl(const Node& n) {
        return n.kind == NodeKind::VarDecl
            || n.kind == NodeKind::FieldDecl
            || n.kind == NodeKind::BitFieldDecl;
    }

    static const Node* find_classbody(const Node& cd) {
        for (const auto& c : cd.children) {
            if (c && c->kind == NodeKind::ClassBody) return c.get();
        }
        return nullptr;
    }

    // =========================================================================
    // Phase B — functions
    // =========================================================================

    void collect_functions(const Node& n) {
        switch (n.kind) {
            case NodeKind::Root:
            case NodeKind::NamespaceBody:
                for (const auto& c : n.children) {
                    if (c) collect_functions(*c);
                }
                return;
            case NodeKind::NamespaceDecl:
                if (n.children.size() >= 2 && n.children[1]) {
                    collect_functions(*n.children[1]);
                }
                return;
            case NodeKind::DeclModifierList:
                if (const Node* w = wrapped_decl(n)) {
                    DeclMods mods = collect_mods(n);
                    if (w->kind == NodeKind::FuncDef
                        || w->kind == NodeKind::FuncDecl) {
                        collect_one_function(*w, nullptr, mods);
                    } else {
                        collect_functions(*w);
                    }
                }
                return;
            case NodeKind::ClassDecl: {
                auto it = class_ast_to_ir_.find(&n);
                if (it == class_ast_to_ir_.end()) return;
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
                            } else if (w->kind == NodeKind::DtorDef
                                       || w->kind == NodeKind::DtorDecl) {
                                collect_one_destructor(*w, cls, mods);
                            } else if (w->kind == NodeKind::CtorDef
                                       || w->kind == NodeKind::CtorDecl) {
                                collect_one_constructor(*w, cls, mods);
                            }
                        }
                    } else if (c->kind == NodeKind::FuncDef
                               || c->kind == NodeKind::FuncDecl) {
                        collect_one_function(*c, cls, {});
                    } else if (c->kind == NodeKind::DtorDef
                               || c->kind == NodeKind::DtorDecl) {
                        collect_one_destructor(*c, cls, {});
                    } else if (c->kind == NodeKind::CtorDef
                               || c->kind == NodeKind::CtorDecl) {
                        collect_one_constructor(*c, cls, {});
                    } else if (c->kind == NodeKind::ClassDecl) {
                        // Nested class — recurse so its methods are
                        // collected against the nested ir::Class.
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
                if (n.kind == NodeKind::FuncDef
                    && n.children.size() >= 4 && n.children.back()) {
                    collect_functions(*n.children.back());
                }
                return;
            case NodeKind::Block:
                for (const auto& c : n.children) {
                    if (c) collect_functions(*c);
                }
                return;
            default:
                return;
        }
    }

    // Modifiers a function's DeclModifierList wrapper can carry. Only
    // the ones IR currently models are tracked; others are absorbed
    // silently so adding new modifiers doesn't break the lower.
    struct DeclMods {
        bool is_constexpr = false;
        bool is_consteval = false;
        bool is_inline = false;
        bool is_virtual = false;
        bool is_friend = false;
        // `static` on a class member function suppresses the implicit
        // `this` parameter; allocator_traits's `allocate` /
        // `deallocate` / `construct` / `destroy` are the path
        // exercising this. Without it, a vector ctor's
        // `allocator_traits<Allocator>::allocate(a, n)` lowers as a
        // two-arg call into a three-param IR Function (`this, a, n`)
        // and reads the wrong slot for `n` — yielding either
        // garbage or a segfault.
        bool is_static = false;
    };

    DeclMods collect_mods(const Node& dml) {
        DeclMods m;
        for (const auto& c : dml.children) {
            if (!c) continue;
            if (c->kind != NodeKind::TokenKw) continue;
            switch (c->keyword_id) {
                case KeywordId::Constexpr: m.is_constexpr = true; break;
                case KeywordId::Consteval: m.is_consteval = true; break;
                case KeywordId::Inline:    m.is_inline    = true; break;
                case KeywordId::Virtual:   m.is_virtual   = true; break;
                case KeywordId::Friend:    m.is_friend    = true; break;
                case KeywordId::Static:    m.is_static    = true; break;
                default: break;
            }
        }
        return m;
    }

    // Last non-TokenKw child of a DeclModifierList — the actual
    // wrapped declaration (FuncDef / ClassDecl / etc.). ChildList
    // doesn't expose reverse iterators, so scan from the back via
    // index.
    static const Node* wrapped_decl(const Node& dml) {
        const std::size_t n = dml.children.size();
        for (std::size_t i = n; i > 0; --i) {
            const auto& c = dml.children[i - 1];
            if (!c) continue;
            if (c->kind != NodeKind::TokenKw) return c.get();
        }
        return nullptr;
    }

    void collect_one_function(const Node& fn_ast, Class* owning, DeclMods mods) {
        if (fn_ast.children.size() < 3) return;
        const Node& name_n = *fn_ast.children[1];
        // Out-of-line member definition — `int Cls::method(...) { ... }`.
        // Name parses as `QualifiedName(Cls, method)`. The in-class
        // declaration already produced a Function*; here we just
        // attach the body so the vtable / direct call paths see a
        // defined implementation rather than a pure-virtual stub.
        if (name_n.kind == NodeKind::QualifiedName
            && name_n.children.size() >= 2
            && name_n.children.back()
            && name_n.children.back()->kind == NodeKind::NameRef
            && fn_ast.children.size() >= 4
            && fn_ast.children[3]
            && fn_ast.children[3]->kind == NodeKind::Block) {
            // Resolve the class component to a `Class*` we already
            // built. Accept a single bare `NameRef` (`Cls::m`) or
            // the simple two-component `Ns::Cls::m`; deeper paths
            // fall through.
            const Node* class_n = name_n.children[name_n.children.size() - 2].get();
            const Declaration* class_decl =
                class_n ? class_n->resolved_decl : nullptr;
            if (!class_decl && class_n
                && class_n->kind == NodeKind::NameRef
                && current_scope_) {
                LookupRequest req;
                req.path = {class_n->text};
                req.from_scope = current_scope_;
                req.kind = LookupKind::Ordinary;
                LookupResult res = lookup(st_, req);
                if (res.found_any() && !res.is_ambiguous
                    && res.candidates.size() == 1) {
                    class_decl = res.candidates.front();
                }
            }
            Class* target_class = nullptr;
            if (class_decl && class_decl->kind == DeclKind::Type
                && class_decl->ast_node) {
                auto it = class_ast_to_ir_.find(class_decl->ast_node);
                if (it != class_ast_to_ir_.end()) {
                    target_class = it->second;
                }
            }
            if (target_class) {
                const std::string_view method_name =
                    name_n.children.back()->text;
                // Pick the unique-named in-class method. If multiple
                // overloads exist we'd need full signature matching;
                // that's a separate ticket — for now we attach to
                // the first body-less match.
                Function* target_fn = nullptr;
                for (Function* m : target_class->methods) {
                    if (m->owning_class != target_class) continue;
                    if (m->name != method_name) continue;
                    if (m->body) continue;
                    if (target_fn) { target_fn = nullptr; break; }
                    target_fn = m;
                }
                if (target_fn) {
                    fn_ast_to_ir_.emplace(&fn_ast, target_fn);
                    pending_bodies_.push_back(
                        {target_fn, &fn_ast, target_class});
                    return;
                }
            }
            // Couldn't bind — fall through and skip silently so the
            // existing out-of-line shapes that we don't yet handle
            // (dtor, ctor, deeper qualifiers) don't regress.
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
                        auto it = class_ast_to_ir_.find(cd->ast_node);
                        if (it != class_ast_to_ir_.end()) mclass = it->second;
                    }
                }
                if (mclass) {
                    const_cast<Node&>(name_n).text = method_part;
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
            switch (name_n.punct_id) {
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
                default: return;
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
        }

        auto fn = std::make_unique<Function>();
        fn->name = fn_name;
        fn->return_type = lower_type(*fn_ast.children[0]);
        fn->is_constexpr = mods.is_constexpr;
        fn->is_consteval = mods.is_consteval;
        fn->is_inline    = mods.is_inline;
        fn->is_virtual   = mods.is_virtual;
        fn->is_noexcept  = fn_ast.is_noexcept;
        // Trailing `const` on a member function lands on the FuncDef's
        // `keyword_id`. We only treat methods (owning != null) as
        // const-qualifiable; the flag picks the right overload at
        // member-lookup time when both `T foo()` and `T foo() const`
        // are declared (the `begin()` / `end()` pair on std
        // containers is the canonical case).
        fn->is_const_method =
            owning != nullptr && fn_ast.keyword_id == KeywordId::Const;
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
                v->type = lower_type(*pd.children[0]);
                v->start_loc = pd.start_loc;
                v->ast_back = &pd;
                param_decl_map_.emplace(&pd, v.get());
                fn->params.push_back(std::move(v));
            }
        }

        fn_ast_to_ir_.emplace(&fn_ast, fn.get());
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
    void collect_one_constructor(const Node& ctor_ast, Class* owning,
                                  DeclMods mods) {
        if (!owning) return;
        if (ctor_ast.children.size() < 2) return;
        const Node& params_n = *ctor_ast.children[1];
        if (params_n.kind != NodeKind::ParamList) return;

        auto fn = std::make_unique<Function>();
        // Use just the class's bare name — IR dump prefixes the
        // owning-class name when present, yielding `ClassName::
        // ClassName` in printouts. Method-list lookups distinguish
        // ctor from regular methods via `is_constructor`.
        fn->name = owning->name;
        fn->return_type = module_->types.void_t();
        fn->is_constexpr = mods.is_constexpr;
        fn->is_consteval = mods.is_consteval;
        fn->is_inline    = mods.is_inline;
        fn->is_noexcept  = ctor_ast.is_noexcept;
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

        // Source params.
        for (const auto& pd : params_n.children) {
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            if (pd->children.empty()) continue;
            auto pv = std::make_unique<Variable>();
            pv->type = lower_type(*pd->children[0]);
            pv->start_loc = pd->start_loc;
            pv->ast_back = pd.get();
            if (pd->children.size() >= 2 && pd->children[1]
                && pd->children[1]->kind == NodeKind::NameRef) {
                pv->name = pd->children[1]->text;
            }
            fn->params.push_back(std::move(pv));
        }

        fn_ast_to_ir_.emplace(&ctor_ast, fn.get());
        if (ctor_ast.kind == NodeKind::CtorDef) {
            pending_bodies_.push_back({fn.get(), &ctor_ast, owning});
        }
        owning->methods.push_back(fn.get());
        module_->functions.push_back(std::move(fn));
    }

    void collect_one_destructor(const Node& dtor_ast, Class* owning,
                                DeclMods mods) {
        if (!owning) return;
        if (dtor_ast.children.empty()) return;

        auto fn = std::make_unique<Function>();
        // Use `~ClassName` as the synthetic name so dumps stay
        // readable and inherited-method lists distinguish base vs
        // derived dtors before the override-match step folds them.
        std::string buf = "~";
        buf.append(owning->name);
        fn->name = st_.intern(buf);
        fn->return_type = module_->types.void_t();
        fn->is_constexpr = mods.is_constexpr;
        fn->is_consteval = mods.is_consteval;
        fn->is_inline    = mods.is_inline;
        fn->is_virtual   = mods.is_virtual;
        fn->is_noexcept  = dtor_ast.is_noexcept;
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

        fn_ast_to_ir_.emplace(&dtor_ast, fn.get());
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

    // =========================================================================
    // Implicit destructor synthesis. Every class needs a dtor Function
    // so scope-exit cleanup can call something — classes without a
    // user-defined `~T()` get an empty Function here. Member-wise
    // destruction lands in `append_member_destruction_to_dtors` after
    // body lowering, so both user-written and synthetic dtors share
    // the same per-field-dtor tail.
    // =========================================================================

    // B3 Tier 2c — for each `__cpplet_coro_*` compiler-builtin
    // Declaration that scope-builder injected, synth a stub
    // `ir::Function` and register it in `fn_ast_to_ir_`. The stub's
    // body stays empty — the tree-interp's `Call` evaluator looks
    // at the callee's name and dispatches the intrinsic behaviour
    // before falling through to the body. Without this, lower_call
    // can't resolve a callee for the AST's `__cpplet_coro_*(...)`
    // expressions and emits a "call target unresolved" placeholder.
    void register_cpplet_intrinsic_stubs() {
        for (auto& kv : st_.root().by_name) {
            for (const Declaration* d : kv.second) {
                if (!d || !d->is_compiler_builtin) continue;
                if (d->kind != DeclKind::Function) continue;
                if (d->name.size() < 9
                    || d->name.substr(0, 9) != "__cpplet_") continue;
                if (!d->ast_node) continue;
                if (fn_ast_to_ir_.count(d->ast_node)) continue;
                auto fn = std::make_unique<Function>();
                fn->name = d->name;
                fn->return_type = module_->types.void_t();
                fn->ast_back = d->ast_node;
                fn_ast_to_ir_[d->ast_node] = fn.get();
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
    void collect_globals(const Node& n) {
        collect_globals_inner(n, &st_.root());
    }
    void collect_globals_inner(const Node& n, Scope* parent_scope) {
        switch (n.kind) {
            case NodeKind::Root:
            case NodeKind::NamespaceBody:
                for (const auto& c : n.children) {
                    if (c) collect_globals_inner(*c, parent_scope);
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
                        collect_globals_inner(*c, inner_scope);
                    }
                }
                return;
            }
            case NodeKind::DeclModifierList:
                // `inline T name = …;` / `constexpr T name = …;` — the
                // VarDecl sits as the last non-keyword child.
                for (std::size_t k = n.children.size(); k > 0; --k) {
                    const Node* c = n.children[k - 1].get();
                    if (!c) continue;
                    if (c->kind == NodeKind::TokenKw) continue;
                    collect_globals_inner(*c, parent_scope);
                    break;
                }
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
                current_scope_ = saved_scope;
                if (!type) return;
                auto gv = std::make_unique<GlobalVar>();
                gv->name = d->name;
                gv->type = type;
                gv->start_loc = n.start_loc;
                gv->ast_back = &n;
                global_var_map_[d] = gv.get();
                module_->globals.push_back(std::move(gv));
                return;
            }
            default:
                return;
        }
    }

    // After bodies are lowered, walk the namespace-scope VarDecls
    // again and lower their initializer expressions. Class-typed
    // brace-init reuses the same machinery as in-body var-decls
    // (`build_class_brace_init_block` — wrapped here to yield a
    // plain rvalue rather than a Block of assigns; for V1 we just
    // store the InitList as `Construct` if the type is a class).
    void lower_global_initializers() {
        for (auto& gv : module_->globals) {
            if (!gv || !gv->ast_back) continue;
            const Node& vd = *gv->ast_back;
            if (vd.children.size() < 3 || !vd.children[2]) continue;
            const Node& init_ast = *vd.children[2];
            // Class-type aggregate init via brace-init list: emit a
            // `Construct` with each element as a child so the interp
            // materialises a ValueList directly. Same trick we use
            // inside the in-body class brace-init path.
            if (gv->type
                && gv->type->kind == TypeKind::Struct
                && gv->type->class_def
                && init_ast.kind == NodeKind::InitList) {
                Class* cls = gv->type->class_def;
                // Brace-elision ([dcl.init.aggr]/16): if the class
                // has exactly one own data member of array type and
                // the init list isn't already wrapped in a nested
                // brace, wrap the elements as the array's init.
                // Mirrors the local-VarDecl path.
                std::size_t own_count = 0;
                TypePtr single_field_type;
                for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                    if (i < cls->field_origin.size()
                        && cls->field_origin[i] == cls) {
                        if (own_count == 0) {
                            single_field_type = cls->fields[i].type;
                        }
                        ++own_count;
                    }
                }
                const bool elision =
                    own_count == 1
                    && single_field_type
                    && single_field_type->kind == TypeKind::Array
                    && init_ast.children.size() >= 1
                    && (init_ast.children.size() > 1
                         || (init_ast.children[0]
                              && init_ast.children[0]->kind
                                  != NodeKind::InitList));
                auto out = make_node(IrKind::Construct, init_ast);
                out->class_ref = cls;
                out->type = gv->type;
                if (elision) {
                    auto inner = make_node(IrKind::Construct, init_ast);
                    inner->type = single_field_type;
                    for (const auto& e : init_ast.children) {
                        if (!e) continue;
                        auto ir = to_rvalue(lower_expr(*e));
                        if (!ir) continue;
                        inner->children.push_back(std::move(ir));
                    }
                    out->children.push_back(std::move(inner));
                } else {
                    for (const auto& e : init_ast.children) {
                        if (!e) continue;
                        auto ir = to_rvalue(lower_expr(*e));
                        if (!ir) continue;
                        out->children.push_back(std::move(ir));
                    }
                }
                gv->init = std::move(out);
                continue;
            }
            // Array-type aggregate init via brace-init list: same
            // `Construct` shape but with `class_ref == nullptr` —
            // the tree-interp's Construct branch fills a ValueList
            // from the children in declaration order. Used for
            // namespace-scope `constexpr int arr[3] = {1, 2, 3};` so
            // the global cell holds the array's element values.
            if (gv->type
                && gv->type->kind == TypeKind::Array
                && init_ast.kind == NodeKind::InitList) {
                auto out = make_node(IrKind::Construct, init_ast);
                out->class_ref = nullptr;
                out->type = gv->type;
                for (const auto& e : init_ast.children) {
                    if (!e) continue;
                    auto ir = to_rvalue(lower_expr(*e));
                    if (!ir) continue;
                    out->children.push_back(std::move(ir));
                }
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
            auto ir = to_rvalue(lower_expr(init_ast));
            if (ir && ir->kind != IrKind::Placeholder) {
                gv->init = std::move(ir);
            }
        }
    }

    void synthesize_implicit_destructors() {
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
            std::string buf = "~";
            buf.append(cls->name);
            fn->name = st_.intern(buf);
            fn->return_type = module_->types.void_t();
            fn->is_destructor = true;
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
    }

    // Lower the AST nodes captured at flatten time for each Field's
    // default member initializer (`int x = 5;` / `int z{42};`) into
    // standalone IR. Runs after function bodies so the existing
    // `lower_expr` machinery has all the type / scope state it needs.
    // The interpreter consults `Class::field_init_ir` when default-
    // constructing a Value of class type — see
    // `Interpreter::default_value` in tree_interp.cpp.
    void lower_member_initializers() {
        for (const auto& cls : module_->classes) {
            if (!cls) continue;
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
                current_fn_ = nullptr;
                current_class_ = origin;
                this_var_ = nullptr;
                IrNodePtr ir;
                // Class-typed multi-element brace-init for a member —
                // `struct C { Point p = {7, 13}; };`. The AST init is
                // an InitList against the field's class type; build an
                // `IrKind::Construct` so the interp materialises a
                // ValueList shape directly (the field's slot in
                // `default_value`'s ValueList walks into the Construct
                // op).
                TypePtr field_t = cls->fields[i].type;
                Class* field_cls = (field_t && field_t->kind == TypeKind::Struct)
                                      ? field_t->class_def : nullptr;
                if (field_cls
                    && ast->kind == NodeKind::InitList
                    && ast->children.size() >= 2) {
                    ir = lower_class_construct(*ast, field_cls, field_t);
                }
                if (!ir) {
                    ir = to_rvalue(lower_expr(*ast));
                }
                current_scope_ = saved;
                current_fn_ = saved_fn;
                current_class_ = saved_cls;
                this_var_ = saved_this;
                if (!ir) continue;
                cls->field_init_ir[i] = std::move(ir);
            }
        }
    }

    // Lower `{e0, e1, …}` / `{.a = e0, .b = e1, …}` against the class
    // type `cls` into an `IrKind::Construct` node — children are the
    // arg values in the class's own-field declaration order; the
    // interpreter walks `class_ref->fields` and materialises a
    // ValueList. Returns null if any element doesn't lower or the
    // designated form references an unknown field.
    IrNodePtr lower_class_construct(const Node& init_list,
                                      Class* cls,
                                      TypePtr cls_type) {
        if (!cls) return nullptr;
        // Index args by own-field position.
        std::size_t own_count = 0;
        TypePtr single_field_type;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i < cls->field_origin.size() && cls->field_origin[i] == cls) {
                if (own_count == 0) single_field_type = cls->fields[i].type;
                ++own_count;
            }
        }
        // Brace-elision ([dcl.init.aggr]/16): when the class has
        // exactly one own data member of array type and the init
        // list isn't already wrapped in a nested brace-init, treat
        // each top-level element as one array slot. Mirrors the
        // VarDecl-side path in `build_class_brace_init_block`.
        // Required by `std::array{1, 2, 3}`-style prvalues that flow
        // through `substitute_constexpr_locals` (which wraps multi-
        // element InitLists as `CallExpr(Type, InitList)`).
        if (own_count == 1
            && single_field_type
            && single_field_type->kind == TypeKind::Array
            && init_list.children.size() >= 1
            && (init_list.children.size() > 1
                 || (init_list.children[0]
                      && init_list.children[0]->kind != NodeKind::InitList))) {
            // Build a `Construct` whose single child is an inner
            // Construct of the array.
            auto inner = make_node(IrKind::Construct, init_list);
            inner->type = single_field_type;
            for (const auto& elem : init_list.children) {
                if (!elem) continue;
                auto val_ir = to_rvalue(lower_expr(*elem));
                if (!val_ir) return nullptr;
                inner->children.push_back(std::move(val_ir));
            }
            auto out = make_node(IrKind::Construct, init_list);
            out->class_ref = cls;
            out->type = cls_type;
            out->children.push_back(std::move(inner));
            return out;
        }
        std::vector<IrNodePtr> arg_irs(own_count);
        auto own_idx_by_name = [&](std::string_view nm) -> std::size_t {
            std::size_t k = 0;
            for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                if (i < cls->field_origin.size() && cls->field_origin[i] == cls) {
                    if (cls->fields[i].name == nm) return k;
                    ++k;
                }
            }
            return SIZE_MAX;
        };
        std::size_t positional = 0;
        for (const auto& elem : init_list.children) {
            if (!elem) continue;
            std::size_t slot;
            const Node* val_ast = elem.get();
            if (elem->kind == NodeKind::DesignatedInit) {
                if (elem->children.size() < 2) return nullptr;
                const Node& fname = *elem->children[0];
                if (fname.kind != NodeKind::NameRef) return nullptr;
                slot = own_idx_by_name(fname.text);
                if (slot == SIZE_MAX) return nullptr;
                val_ast = elem->children[1].get();
            } else {
                slot = positional++;
            }
            if (slot >= own_count) return nullptr;
            if (!val_ast) return nullptr;
            arg_irs[slot] = to_rvalue(lower_expr(*val_ast));
            if (!arg_irs[slot]) return nullptr;
        }
        auto out = make_node(IrKind::Construct, init_list);
        out->class_ref = cls;
        out->type = cls_type;
        for (auto& a : arg_irs) {
            out->children.push_back(a ? std::move(a) : nullptr);
        }
        return out;
    }

    // Walk every dtor body and append `Call(member_dtor, &this->field)`
    // for each class-typed field, in reverse declaration order. Runs
    // after `lower_bodies` so user-written code (including any
    // already-injected scope-exit dtor calls for the dtor's own locals)
    // sits ahead of the member-destruction tail. Reverse order matches
    // the C++ rule from [class.dtor].
    void append_member_destruction_to_dtors() {
        for (const auto& fn : module_->functions) {
            if (!fn || !fn->is_destructor) continue;
            if (!fn->body) continue;
            Class* cls = fn->owning_class;
            if (!cls) continue;
            Variable* this_var = fn->params.empty()
                                     ? nullptr
                                     : fn->params.front().get();
            if (!this_var) continue;
            // Walk the class's OWN fields (not inherited ones — those
            // get destroyed transitively by the base dtor calls
            // appended below). Reverse declaration order per
            // [class.dtor].
            for (std::size_t i = cls->fields.size(); i > 0; --i) {
                const std::size_t idx = i - 1;
                if (cls->field_origin[idx] != cls) continue;  // inherited
                TypePtr ft = cls->fields[idx].type;
                if (!ft || ft->kind != TypeKind::Struct
                    || !ft->class_def) continue;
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
        }
    }

    // Build `Call(~Base, &this->base_subobject)`. The base subobject
    // lives at the slot in `derived->fields` whose origin == base;
    // FieldAccess into that slot yields the nested base Value, and
    // taking its address gives the `Base*` the dtor expects. With the
    // nested layout, the base dtor then indexes into its own subobj
    // payload using its own (subobj-mode) field indices — no offset
    // arithmetic on the pointer.
    IrNodePtr emit_base_dtor_call(Variable* this_var, Class* derived,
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
    IrNodePtr emit_member_dtor_call(Variable* this_var, Class* cls,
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

    // Common helper: emit `Call(~T)` followed by `Call(~V)` for each
    // virtual base subobject of T, in reverse `virtual_subobjects`
    // order. Each call uses a fresh lvalue built by `lv_factory` (the
    // IR doesn't share subtrees, so every Call gets its own copy of
    // the addressee expression). Returns either a single ExprStmt
    // (no vbases) or a Block wrapping the sequence.
    template <typename Factory>
    IrNodePtr build_complete_destruction(Class* obj_cls, TypePtr obj_type,
                                          Function* primary_dtor,
                                          Factory lv_factory,
                                          const Node& src) {
        auto seq = make_node(IrKind::Block, src);
        auto emit = [&](IrNodePtr lvalue, TypePtr lv_type, Function* d) {
            auto addr = make_node(IrKind::UnaryOp, src);
            addr->un_op = UnOp::AddrOf;
            addr->type = module_->types.pointer_to(lv_type);
            addr->children.push_back(std::move(lvalue));
            auto call = make_node(IrKind::Call, src);
            call->callee = d;
            call->type = module_->types.void_t();
            call->children.push_back(std::move(addr));
            auto stmt = make_node(IrKind::ExprStmt, src);
            stmt->children.push_back(std::move(call));
            seq->children.push_back(std::move(stmt));
        };
        // Primary dtor: receive `&local` directly.
        emit(lv_factory(), obj_type, primary_dtor);
        // Virtual base subobjects live at specific slots in
        // `obj_cls->fields` (the nested layout). Navigate to each
        // vbase slot before calling its dtor so the `this` it
        // receives points at the actual vbase Value, not the
        // most-derived storage root.
        if (obj_cls) {
            for (auto it = obj_cls->virtual_subobjects.rbegin();
                 it != obj_cls->virtual_subobjects.rend(); ++it) {
                Class* vbase = *it;
                if (!vbase) continue;
                Function* vd = find_dtor(vbase);
                if (!vd) continue;
                std::size_t slot_idx = SIZE_MAX;
                for (std::size_t i = 0; i < obj_cls->fields.size(); ++i) {
                    if (obj_cls->field_origin[i] == vbase) {
                        slot_idx = i;
                        break;
                    }
                }
                if (slot_idx == SIZE_MAX) continue;
                auto lv = lv_factory();
                auto fa = make_node(IrKind::FieldAccess, src);
                fa->class_ref = obj_cls;
                fa->field_index = static_cast<std::uint32_t>(slot_idx);
                TypePtr vb_type = module_->types.struct_of(vbase);
                fa->type = vb_type;
                fa->children.push_back(std::move(lv));
                emit(std::move(fa), vb_type, vd);
            }
        }
        if (seq->children.size() == 1) {
            return std::move(seq->children.front());
        }
        return seq;
    }

    // Locate the destructor for a class. Prefers the class's own dtor
    // (user-defined or implicit-synthesised); falls back to inherited
    // — but every class gets its own implicit dtor synthesised before
    // this is called, so inherited fallback should never trigger.
    static Function* find_dtor(Class* cls) {
        if (!cls) return nullptr;
        for (Function* m : cls->methods) {
            if (m && m->is_destructor && m->owning_class == cls) return m;
        }
        for (Function* m : cls->methods) {
            if (m && m->is_destructor) return m;
        }
        return nullptr;
    }

    // =========================================================================
    // Phase D — static_assert collection (after bodies are lowered so
    // the conditions can reference fully-lowered functions / classes).
    // =========================================================================

    void collect_static_asserts(const Node& n, Scope* scope) {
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
                if (n.children.size() < 2 || !n.children[1]) return;
                Scope* ns = st_.scope_for(&n);
                collect_static_asserts(*n.children[1], ns ? ns : scope);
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
                sa.cond = to_rvalue(lower_expr(*n.children[0]));
                current_scope_ = saved;
                // Optional message — second child, a StringLit.
                if (n.children.size() >= 2 && n.children[1]
                    && n.children[1]->kind == NodeKind::StringLit) {
                    sa.message = n.children[1]->text;
                }
                module_->static_asserts.push_back(std::move(sa));
                return;
            }
            default:
                return;
        }
    }

    // =========================================================================
    // Phase C — bodies
    // =========================================================================

    void lower_bodies() {
        // Index-based iteration so on-demand member-template
        // instantiations triggered during body lowering (CB-72 —
        // ctor-template fallback in `build_class_ctor_call_block`)
        // can push new jobs onto the queue without invalidating
        // the iterator.
        for (std::size_t job_idx = 0;
             job_idx < pending_bodies_.size();
             ++job_idx) {
            // Copy by value — `pending_bodies_` may grow during this
            // loop (e.g. CB-72's on-demand ctor-template
            // instantiation), invalidating a reference.
            const BodyJob job = pending_bodies_[job_idx];
            current_fn_ = job.fn;
            current_class_ = job.owning;
            // The first synthetic param is `this` when owning_class is set
            // AND the method is non-static. Static member functions skip
            // the implicit-`this` synthesis in `collect_one_function`, so
            // their first param is the first SOURCE param — not a `this`
            // pointer. Without the `!is_static` guard, an unqualified
            // call to a sibling static method inside a static method
            // (e.g. `compare`'s `lt(s1[i], s2[i])` in
            // `char_traits<char>`) treats the source param as `this`
            // and prepends it as an extra arg.
            this_var_ = (job.owning
                          && !job.fn->is_static
                          && !job.fn->params.empty())
                            ? job.fn->params.front().get()
                            : nullptr;
            var_map_.clear();

            const Node& fn_ast = *job.fn_ast;
            const Node* body_ast = nullptr;
            const Node* mem_init_list = nullptr;
            if (fn_ast.kind == NodeKind::FuncDef
                && fn_ast.children.size() >= 4) {
                body_ast = fn_ast.children[3].get();
            } else if (fn_ast.kind == NodeKind::DtorDef
                       && fn_ast.children.size() >= 2) {
                // `DtorDef` is `(NameRef, Block)` — no return-type or
                // ParamList children. Body sits at index 1.
                body_ast = fn_ast.children[1].get();
            } else if (fn_ast.kind == NodeKind::CtorDef) {
                // `CtorDef` shape: `(NameRef, ParamList,
                // [MemInitList?, Block])`. Pick the Block child and
                // capture the optional `MemInitList` sibling so the
                // body lowering can prepend per-mem-init assigns
                // (`: x(p*2), y(q+1)` → `this->x = p*2; this->y =
                // q+1;`) before the user-written ctor body runs.
                for (const auto& c : fn_ast.children) {
                    if (!c) continue;
                    if (c->kind == NodeKind::MemInitList) {
                        mem_init_list = c.get();
                    } else if (c->kind == NodeKind::Block) {
                        body_ast = c.get();
                    }
                }
            }
            if (!body_ast) continue;  // decl-only

            seed_param_var_map(*job.fn, fn_ast);
            current_scope_ = st_.scope_for(&fn_ast);
            block_locals_.clear();
            temp_counter_ = 0;
            IrNodePtr body = lower_stmt(*body_ast);
            if (mem_init_list && body
                && body->kind == IrKind::Block
                && job.owning) {
                IrNodePtr prologue =
                    build_ctor_mem_init_prologue(*mem_init_list, *job.fn);
                if (prologue) {
                    // Splice the prologue's children to the front of
                    // the body Block so the mem-init assigns run
                    // before the ctor body. Both are Blocks; we
                    // merge to avoid an extra scope-frame.
                    std::vector<IrNodePtr> merged;
                    merged.reserve(prologue->children.size()
                                     + body->children.size());
                    for (auto& c : prologue->children) {
                        merged.push_back(std::move(c));
                    }
                    for (auto& c : body->children) {
                        merged.push_back(std::move(c));
                    }
                    body->children = std::move(merged);
                }
            }
            job.fn->body = std::move(body);
        }
    }

    // Build a Block holding one `Assign(FieldAccess(*this, idx), expr)`
    // ExprStmt per `MemInit(field_name, ArgList(expr))` in the
    // ctor's mem-init-list. Mem-inits that name a base class (rather
    // than a data member) are skipped — base-class ctor delegation
    // isn't wired up yet; the body still runs but inherited subobject
    // init falls back to default_value (a known gap, separate fix).
    IrNodePtr build_ctor_mem_init_prologue(const Node& mem_init_list,
                                             const Function& fn) {
        Class* cls = fn.owning_class;
        if (!cls) return nullptr;
        Variable* this_param = fn.params.empty()
                                  ? nullptr : fn.params.front().get();
        if (!this_param) return nullptr;
        auto block = make_node(IrKind::Block, mem_init_list);
        for (const auto& c : mem_init_list.children) {
            if (!c || c->kind != NodeKind::MemInit) continue;
            if (c->children.size() < 2) continue;
            const Node& name_n = *c->children[0];
            const Node& args_n = *c->children[1];
            if (name_n.kind != NodeKind::NameRef) continue;
            // Find the field by name in the class's own fields.
            std::uint32_t field_idx = UINT32_MAX;
            TypePtr field_type;
            for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                if (i < cls->field_origin.size()
                    && cls->field_origin[i] != cls) continue;
                if (cls->fields[i].name == name_n.text) {
                    field_idx = static_cast<std::uint32_t>(i);
                    field_type = cls->fields[i].type;
                    break;
                }
            }
            if (field_idx == UINT32_MAX) continue;
            // ArgList → first expression. C++ allows multiple args
            // for class-typed fields invoking a ctor (`: p(a, b)`);
            // V1 only handles a single expression. Multi-arg mem-
            // inits to class-typed fields land as a placeholder via
            // the empty-children fall-through.
            if (args_n.kind != NodeKind::ArgList
                || args_n.children.empty()
                || !args_n.children[0]) continue;
            const Node& init_expr = *args_n.children[0];
            auto rhs = to_rvalue(lower_expr(init_expr));
            if (!rhs) continue;
            // `*this` lvalue → field access.
            auto this_ref = make_node(IrKind::VarRef, *c);
            this_ref->var_ref = this_param;
            this_ref->type = this_param->type;
            auto deref = make_node(IrKind::UnaryOp, *c);
            deref->un_op = UnOp::Deref;
            deref->type = module_->types.struct_of(cls);
            deref->children.push_back(std::move(this_ref));
            auto fa = make_node(IrKind::FieldAccess, *c);
            fa->class_ref = cls;
            fa->field_index = field_idx;
            fa->type = field_type;
            fa->children.push_back(std::move(deref));
            auto assign = make_node(IrKind::Assign, *c);
            assign->type = field_type;
            assign->children.push_back(std::move(fa));
            assign->children.push_back(std::move(rhs));
            auto stmt = make_node(IrKind::ExprStmt, *c);
            stmt->children.push_back(std::move(assign));
            block->children.push_back(std::move(stmt));
        }
        return block;
    }

    void seed_param_var_map(Function& fn, const Node& fn_ast) {
        // Dtors carry no ParamList in the AST — only `this` (synthesised
        // in IR), no user params to seed. Skip cleanly.
        if (fn_ast.kind == NodeKind::DtorDef) return;
        // CtorDef shape: `(NameRef, ParamList, …)` — ParamList at
        // children[1]. FuncDef: `(ReturnType, NameRef, ParamList, …)`
        // — ParamList at children[2].
        std::size_t pl_idx =
            (fn_ast.kind == NodeKind::CtorDef
              || fn_ast.kind == NodeKind::CtorDecl) ? 1 : 2;
        if (pl_idx >= fn_ast.children.size()) return;
        const Node& params_n = *fn_ast.children[pl_idx];
        // Skip synth `this` (param 0 for non-static methods).
        const std::size_t fn_param_offset =
            (fn.owning_class && !fn.is_static) ? 1 : 0;
        std::size_t i = 0;
        for (const auto& pd_ptr : params_n.children) {
            if (!pd_ptr || pd_ptr->kind != NodeKind::ParamDecl) continue;
            if (pd_ptr->children.size() < 2) { ++i; continue; }
            Variable* var = (fn_param_offset + i < fn.params.size())
                                ? fn.params[fn_param_offset + i].get()
                                : nullptr;
            if (!var) { ++i; continue; }
            Scope* fn_scope = st_.scope_for(&fn_ast);
            if (fn_scope) {
                const auto* decls = fn_scope->find_direct(
                    pd_ptr->children[1]->text);
                if (decls) {
                    for (Declaration* d : *decls) {
                        if (d->ast_node == pd_ptr.get()) {
                            var_map_[d] = var;
                            break;
                        }
                    }
                }
            }
            ++i;
        }
    }

    // =========================================================================
    // Type lowering
    // =========================================================================

    // Compute the byte size of an IR type for `sizeof` / `alignof`
    // folding. Returns -1 when the type's layout isn't computable
    // (incomplete struct, function type, void). Sizes:
    //   * Bool       — 1 byte.
    //   * Int/Float  — `bits / 8` (rounded up).
    //   * Pointer/   — cpplet's pointer width is 64-bit on every
    //     Reference    target the tree-interp emulates.
    //   * Array      — elem size × elem count.
    //   * Struct     — sum of (best-effort layout-aware) field
    //     sizes. cpplet's IR doesn't yet model padding; for
    //     `sizeof(T) >= N` probes the underestimate is fine. A
    //     true layout pass can refine this later.
    std::int64_t sizeof_of_type(TypePtr t) const {
        if (!t) return -1;
        switch (t->kind) {
            case TypeKind::Void:      return -1;
            case TypeKind::Bool:      return 1;
            case TypeKind::Int:       return (t->int_.bits + 7) / 8;
            case TypeKind::Float:     return (t->float_.bits + 7) / 8;
            case TypeKind::Pointer:
            case TypeKind::Reference: return 8;
            case TypeKind::Array: {
                if (!t->array.elem) return -1;
                std::int64_t elem = sizeof_of_type(t->array.elem);
                if (elem < 0) return -1;
                return elem * static_cast<std::int64_t>(t->array.size);
            }
            case TypeKind::Struct: {
                if (!t->class_def) return -1;
                std::int64_t total = 0;
                for (const auto& f : t->class_def->fields) {
                    std::int64_t fs = sizeof_of_type(f.type);
                    if (fs < 0) return -1;
                    total += fs;
                }
                return total > 0 ? total : 1;
            }
            case TypeKind::Function:  return 8;  // fn-ptr-sized
        }
        return -1;
    }

    TypePtr lower_type(const Node& t) {
        // Recursion-depth guard against cyclic / unbounded alias
        // chains. Forty levels is comfortably more than any real
        // type-alias depth (`vector<int>::iterator::value_type`
        // tops out at ~10) but well below the stack limit. The
        // counter is thread-local so it doesn't interfere with
        // concurrent compilations.
        static thread_local int depth = 0;
        if (depth > 40) return nullptr;
        ++depth;
        struct DepthGuard {
            int* p;
            ~DepthGuard() { --*p; }
        } guard{&depth};
        auto& a = module_->types;
        switch (t.kind) {
            case NodeKind::BuiltinType: {
                const bool is_unsigned =
                    (t.type_modifiers & kTypeModUnsigned) != 0;
                const bool is_short =
                    (t.type_modifiers & kTypeModShort) != 0;
                const bool is_long =
                    (t.type_modifiers & kTypeModLong) != 0;
                const bool is_longlong =
                    (t.type_modifiers & kTypeModLongLong) != 0;
                switch (t.keyword_id) {
                    case KeywordId::Void:    return a.void_t();
                    case KeywordId::Bool:    return a.bool_t();
                    case KeywordId::Int: {
                        // C++ integer width hierarchy: `short int`/`short`
                        // is 16-bit, plain `int` is 32-bit, `long int`
                        // and `long long int` are 64-bit. Plain `signed`/
                        // `unsigned` defaults to 32-bit. Sign comes from
                        // the explicit modifier (signed default).
                        std::uint8_t bits = 32;
                        if (is_short) bits = 16;
                        else if (is_longlong || is_long) bits = 64;
                        return a.int_t(bits, !is_unsigned);
                    }
                    case KeywordId::Short:
                        return a.int_t(16, !is_unsigned);
                    case KeywordId::Long:
                        return a.int_t(64, !is_unsigned);
                    case KeywordId::Char: {
                        // `char` is implementation-defined signed/unsigned;
                        // cpplet treats plain `char` as signed (matches the
                        // common Linux/macOS x86_64 ABI). `unsigned char` /
                        // `signed char` honor the modifier explicitly.
                        const bool sgn =
                            !is_unsigned;
                        return a.int_t(8, sgn);
                    }
                    case KeywordId::Char8T:  return a.int_t(8, false);
                    case KeywordId::Char16T: return a.int_t(16, false);
                    case KeywordId::Char32T: return a.int_t(32, false);
                    case KeywordId::WCharT:  return a.int_t(32, true);
                    case KeywordId::Float: {
                        // `long double` carries `KeywordId::Float` plus
                        // kTypeModLong (cpplet's parser folds it that way),
                        // mapped to 80-bit (x86) but we use 128 for cpplet.
                        if (is_long) return a.float_t(128);
                        return a.float_t(32);
                    }
                    case KeywordId::Double: {
                        if (is_long) return a.float_t(128);
                        return a.float_t(64);
                    }
                    // C++23 extended FP types — map to the natural bit
                    // width. `__bf16` is 16 bits like _Float16 (different
                    // layout but same IR carrier here).
                    case KeywordId::Float16:  return a.float_t(16);
                    case KeywordId::Float32:  return a.float_t(32);
                    case KeywordId::Float64:  return a.float_t(64);
                    case KeywordId::Float128: return a.float_t(128);
                    case KeywordId::BFloat16: return a.float_t(16);
                    default:                 return nullptr;
                }
            }
            case NodeKind::PointerType:
                return t.children.empty()
                    ? nullptr
                    : a.pointer_to(lower_type(*t.children[0]));
            case NodeKind::FunctionType: {
                // `R(Args...)` — mapped to a Function-kind type. The
                // typical containing shape is `Pointer(Function(...))`
                // for a function pointer (`int(*)(int)`) or
                // `Reference(Function(...))` for a function reference.
                if (t.children.size() < 2) return nullptr;
                TypePtr ret = lower_type(*t.children[0]);
                if (!ret) return nullptr;
                std::vector<TypePtr> params;
                const Node& pl = *t.children[1];
                if (pl.kind == NodeKind::ParamList) {
                    for (const auto& pd : pl.children) {
                        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                        if (pd->children.empty()) continue;
                        TypePtr pt = lower_type(*pd->children[0]);
                        if (!pt) return nullptr;
                        params.push_back(pt);
                    }
                }
                return a.function_of(ret, std::move(params));
            }
            case NodeKind::ReferenceType:
                return t.children.empty()
                    ? nullptr
                    : a.reference_to(lower_type(*t.children[0]));
            case NodeKind::ArrayType: {
                if (t.children.size() < 2) return nullptr;
                TypePtr elem = lower_type(*t.children[0]);
                if (!elem) return nullptr;
                // Size must be an integer literal for V1 — VLA-style
                // dynamic sizes are not modelled (constexpr-folded
                // sizes could be lifted to literals upstream).
                std::uint32_t size = 0;
                if (t.children[1]->kind == NodeKind::IntegerLit) {
                    size = static_cast<std::uint32_t>(t.children[1]->int_value);
                }
                return a.array_of(elem, size);
            }
            case NodeKind::QualifiedType:
                // Phase 5: peel qualifiers — we don't model cv on
                // types at the IR level yet.
                return t.children.empty()
                    ? nullptr
                    : lower_type(*t.children[0]);
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
                // `Cls<args>::member` — QualifiedName whose first
                // component is a TemplateId. Resolve the head via
                // canonical-name lookup against the instance
                // registry, then look up `member` in the instance's
                // class scope. Member is typically a using-alias
                // whose target lower_type recursively resolves.
                if (t.kind == NodeKind::QualifiedName
                    && t.children.size() >= 2
                    && t.children[0]
                    && t.children[0]->kind == NodeKind::TemplateId
                    && t.children.back()
                    && t.children.back()->kind == NodeKind::NameRef) {
                    TypePtr inner_t = lower_type(*t.children[0]);
                    if (inner_t
                        && inner_t->kind == TypeKind::Struct
                        && inner_t->class_def
                        && inner_t->class_def->ast_back) {
                        Scope* inst_scope =
                            st_.scope_for(inner_t->class_def->ast_back);
                        if (inst_scope) {
                            const std::string_view leaf =
                                t.children.back()->text;
                            const auto* hit =
                                inst_scope->find_direct(leaf);
                            if (hit && !hit->empty()) {
                                for (Declaration* dd : *hit) {
                                    if (!dd || !dd->ast_node) continue;
                                    if (dd->kind != DeclKind::Type
                                        && dd->kind != DeclKind::TypeAlias) {
                                        continue;
                                    }
                                    const Node& ad = *dd->ast_node;
                                    if (ad.kind == NodeKind::UsingAliasDecl
                                        && ad.children.size() >= 2) {
                                        return lower_type(*ad.children[1]);
                                    }
                                    if (ad.kind == NodeKind::TypedefDecl
                                        && ad.children.size() >= 2) {
                                        return lower_type(*ad.children[0]);
                                    }
                                }
                            }
                        }
                    }
                    // Primary-template fallback: the class instance
                    // wasn't materialised in `module_->classes`, so
                    // there's no inst_scope to look the member up in.
                    // Reach into the primary class template, find the
                    // member-alias by leaf name, and substitute its
                    // target with the TemplateId's args bound to the
                    // primary's params. Required when the member-alias
                    // is consumed only as a "trait" through a nested
                    // `using` chain (`using R = typename
                    // CTBase<M, N>::type;`) — nothing else asks for
                    // CTBase<int, int> directly, so it never enters the
                    // class registry. CB-29.
                    if (!inner_t) {
                        const Node& tid = *t.children[0];
                        if (tid.children.size() >= 2
                            && tid.children[0]
                            && tid.children[0]->kind == NodeKind::NameRef) {
                            const Declaration* primary =
                                tid.children[0]->resolved_decl;
                            // Skip when the primary has partial
                            // specialisations: matching the right
                            // partial spec for the given TemplateId
                            // args is the picker's job, and walking
                            // only the primary body would yield the
                            // wrong member-alias target (e.g.
                            // `remove_reference<int&>` would chase
                            // through the primary's `using type = T;`
                            // and return `int&` instead of letting
                            // the `<T&>` partial spec strip the ref).
                            bool primary_has_partial_specs = false;
                            if (primary) {
                                LookupRequest psreq;
                                psreq.path = {tid.children[0]->text};
                                psreq.from_scope = current_scope_
                                    ? current_scope_ : &st_.root();
                                psreq.kind = LookupKind::Ordinary;
                                LookupResult psres = lookup(st_, psreq);
                                for (const Declaration* dd : psres.candidates) {
                                    if (!dd) continue;
                                    if (dd->is_specialization
                                        || dd->specialization_of) {
                                        primary_has_partial_specs = true;
                                        break;
                                    }
                                }
                            }
                            if (primary && primary->ast_node
                                && primary->ast_node->kind
                                        == NodeKind::ClassDecl
                                && primary->template_decl_node
                                && !primary_has_partial_specs) {
                                const Node& tdecl =
                                    *primary->template_decl_node;
                                if (tdecl.kind == NodeKind::TemplateDecl
                                    && tdecl.children.size() >= 2) {
                                    SubstitutionMap mapping;
                                    const Node& cparams =
                                        *tdecl.children[0];
                                    const Node& cargs =
                                        *tid.children[1];
                                    if (cparams.kind == NodeKind::TemplateParamList
                                        && cargs.kind == NodeKind::TemplateArgList) {
                                        for (std::size_t k = 0;
                                             k < cparams.children.size()
                                                && k < cargs.children.size();
                                             ++k) {
                                            const Node& pn =
                                                *cparams.children[k];
                                            const Node* nm = nullptr;
                                            if (pn.kind == NodeKind::TemplateTypeParam
                                                && !pn.children.empty()
                                                && pn.children[0]
                                                && pn.children[0]->kind
                                                        == NodeKind::NameRef) {
                                                nm = pn.children[0].get();
                                            } else if (pn.kind == NodeKind::TemplateNonTypeParam
                                                       && pn.children.size() >= 2
                                                       && pn.children[1]
                                                       && pn.children[1]->kind
                                                                == NodeKind::NameRef) {
                                                nm = pn.children[1].get();
                                            }
                                            if (!nm) continue;
                                            mapping[nm->text] =
                                                cargs.children[k].get();
                                        }
                                    }
                                    // Walk the primary's ClassBody for
                                    // a UsingAliasDecl / TypedefDecl
                                    // whose leaf name matches.
                                    const std::string_view leaf =
                                        t.children.back()->text;
                                    const Node& cdecl =
                                        *primary->ast_node;
                                    const Node* body = nullptr;
                                    for (const auto& c : cdecl.children) {
                                        if (c && c->kind == NodeKind::ClassBody) {
                                            body = c.get();
                                            break;
                                        }
                                    }
                                    // Identity-stub gate: `using type = T;`
                                    // where T is one of the primary's
                                    // template params. The fallback can
                                    // safely substitute and return for
                                    // BuiltinType / class args (CB-29's
                                    // CTBase usage), but reference- /
                                    // cv-qualified args land on the
                                    // semantically wrong answer (stub
                                    // doesn't actually decay). In those
                                    // cases bail and let the caller see
                                    // null — matches the pre-fix
                                    // behaviour that the make_pair_basic
                                    // test relied on.
                                    auto is_identity_stub =
                                        [&](const Node& target_body) -> bool {
                                        if (target_body.kind != NodeKind::NameRef) {
                                            return false;
                                        }
                                        return mapping.count(target_body.text) != 0;
                                    };
                                    auto arg_has_ref_or_cv =
                                        [](const Node& arg) -> bool {
                                        return arg.kind == NodeKind::ReferenceType
                                            || arg.kind == NodeKind::QualifiedType;
                                    };
                                    if (body) {
                                        for (const auto& m : body->children) {
                                            if (!m) continue;
                                            if (m->kind == NodeKind::UsingAliasDecl
                                                && m->children.size() >= 2
                                                && m->children[0]
                                                && m->children[0]->kind
                                                        == NodeKind::NameRef
                                                && m->children[0]->text == leaf) {
                                                if (is_identity_stub(*m->children[1])) {
                                                    auto it = mapping.find(
                                                        m->children[1]->text);
                                                    if (it != mapping.end()
                                                        && it->second
                                                        && arg_has_ref_or_cv(*it->second)) {
                                                        break;
                                                    }
                                                }
                                                SubstitutionResult sr =
                                                    substitute(*m->children[1], mapping);
                                                if (sr.ok && sr.tree) {
                                                    if (TypePtr peeled = lower_type(*sr.tree)) {
                                                        return peeled;
                                                    }
                                                }
                                                break;
                                            }
                                            if (m->kind == NodeKind::TypedefDecl
                                                && m->children.size() >= 2
                                                && m->children[1]
                                                && m->children[1]->kind
                                                        == NodeKind::NameRef
                                                && m->children[1]->text == leaf) {
                                                if (is_identity_stub(*m->children[0])) {
                                                    auto it = mapping.find(
                                                        m->children[0]->text);
                                                    if (it != mapping.end()
                                                        && it->second
                                                        && arg_has_ref_or_cv(*it->second)) {
                                                        break;
                                                    }
                                                }
                                                SubstitutionResult sr =
                                                    substitute(*m->children[0], mapping);
                                                if (sr.ok && sr.tree) {
                                                    if (TypePtr peeled = lower_type(*sr.tree)) {
                                                        return peeled;
                                                    }
                                                }
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                // Alias chase: `using B = …;` or `typedef … B;`. The
                // lookup here does a direct lookup (not
                // resolve_class_decl, which only returns ClassDecl-
                // ast Declarations); aliases land on UsingAliasDecl /
                // TypedefDecl, then we re-enter `lower_type` on the
                // target type expression. Bounded depth-4 loop with
                // ast_node-identity cycle break.
                {
                    // Follow `using` / `typedef` aliases at namespace
                    // / function / block scope unconditionally. For
                    // class-scope aliases (`using reference = T&;`
                    // inside a primary template body) the chase is
                    // gated on the target being non-dependent: in the
                    // primary template body `T&` carries a dependent
                    // NameRef and peeling would substitute the
                    // alias's body before instantiation; in the
                    // SUBSTITUTED instance the target is concrete
                    // (`int&` after `T=int`) and the chase is safe.
                    auto alias_scope_eligible =
                        [](const Declaration* dd) {
                        if (!dd || !dd->owning_scope) return false;
                        switch (dd->owning_scope->kind) {
                            case ScopeKind::Namespace:
                            case ScopeKind::Global:
                            case ScopeKind::Function:
                            case ScopeKind::Block:
                                return true;
                            case ScopeKind::Class: {
                                if (!dd->ast_node) return false;
                                const Node& ad = *dd->ast_node;
                                const Node* tgt = nullptr;
                                if (ad.kind == NodeKind::UsingAliasDecl
                                    && ad.children.size() >= 2) {
                                    tgt = ad.children[1].get();
                                } else if (ad.kind == NodeKind::TypedefDecl
                                           && ad.children.size() >= 2) {
                                    tgt = ad.children[0].get();
                                }
                                return tgt
                                       && !tree_has_dependent_name_ref(*tgt);
                            }
                            default:
                                return false;
                        }
                    };
                    int chase = 0;
                    const Node* cur = &t;
                    while (chase < 4
                           && (cur->kind == NodeKind::NameRef
                                || cur->kind == NodeKind::QualifiedName)) {
                        // QualifiedName cur (`A::B::…`) — manual chain
                        // walk that follows using-alias / typedef
                        // targets at each step. The plain `walk_chain`
                        // lookup can't traverse using-alias bodies,
                        // so chains like
                        // `std::chrono::milliseconds::period::num`
                        // (where `milliseconds` is a using-alias to a
                        // duration TemplateId and `period` is itself a
                        // using-alias) need this manual walk to land
                        // on the underlying class instance. Each
                        // component: ordinary find_direct; if it's a
                        // using-alias / typedef, recursively
                        // `lower_type` the target to land on the
                        // class scope. CB-48 deeper half.
                        //
                        // Multi-step QualifiedName chains whose head
                        // is a using-alias to a TemplateId or whose
                        // head is itself a TemplateId / QualifiedName.
                        // For single-step `n::size_type` paths the
                        // existing flat-path lookup below handles
                        // them; we only fire the manual walk when
                        // the flat path can't (alias-of-alias chains
                        // and TemplateId-headed QNs).
                        bool need_manual_walk = false;
                        if (cur->kind == NodeKind::QualifiedName
                            && cur->children.size() >= 2
                            && cur->children[0]) {
                            if (cur->children[0]->kind != NodeKind::NameRef) {
                                need_manual_walk = true;
                            } else if (cur->children[0]->resolved_decl
                                        && cur->children[0]->resolved_decl
                                                ->ast_node) {
                                const NodeKind hk =
                                    cur->children[0]->resolved_decl
                                        ->ast_node->kind;
                                if (hk == NodeKind::UsingAliasDecl
                                    || hk == NodeKind::TypedefDecl) {
                                    need_manual_walk = true;
                                }
                            }
                        }
                        if (need_manual_walk) {
                            // Bootstrap: when children[0] is a complex
                            // head shape (TemplateId / QualifiedName),
                            // recurse via lower_type to get its class
                            // scope; otherwise start from the current
                            // scope chain for the first NameRef walk.
                            const Scope* step_scope = nullptr;
                            std::size_t walk_start = 0;
                            if (cur->children[0]
                                && cur->children[0]->kind
                                        != NodeKind::NameRef) {
                                TypePtr h = lower_type(*cur->children[0]);
                                if (h && h->kind == TypeKind::Struct
                                    && h->class_def
                                    && h->class_def->ast_back) {
                                    step_scope = st_.scope_for(
                                        h->class_def->ast_back);
                                    if (step_scope
                                        && step_scope->kind != ScopeKind::Class) {
                                        for (const Scope* c
                                                : step_scope->children) {
                                            if (c && c->kind == ScopeKind::Class) {
                                                step_scope = c; break;
                                            }
                                        }
                                    }
                                    walk_start = 1;
                                    // Single-component QualifiedName
                                    // (children = [<head>, leaf]): the
                                    // head is the class we wanted; the
                                    // remaining loop iter looks up the
                                    // leaf in that class scope.
                                } else {
                                    break;
                                }
                            } else {
                                step_scope = current_scope_
                                    ? current_scope_ : &st_.root();
                            }
                            bool ok = true;
                            for (std::size_t i = walk_start;
                                 ok && i < cur->children.size(); ++i) {
                                if (!cur->children[i]
                                    || cur->children[i]->kind
                                            != NodeKind::NameRef) {
                                    ok = false; break;
                                }
                                const std::string_view nm =
                                    cur->children[i]->text;
                                // For the first component, walk the
                                // scope chain upward to find any
                                // enclosing match (covers locals,
                                // params, then namespaces). For
                                // subsequent components stay in the
                                // accumulated step_scope.
                                const std::vector<Declaration*>* hit = nullptr;
                                // When walk_start == 0 and i == 0,
                                // we're looking up the first component
                                // by ordinary lookup (scope-chain walk
                                // upward). For subsequent components
                                // (or when walk_start > 0), stay in
                                // the accumulated step_scope.
                                if (i == 0 && walk_start == 0) {
                                    for (const Scope* s = step_scope;
                                         s; s = s->parent) {
                                        if (auto* h = s->find_direct(nm)) {
                                            if (!h->empty()) {
                                                hit = h; break;
                                            }
                                        }
                                    }
                                } else {
                                    hit = step_scope->find_direct(nm);
                                }
                                if (!hit || hit->empty()) {
                                    ok = false; break;
                                }
                                const Declaration* picked = nullptr;
                                for (const Declaration* dd : *hit) {
                                    if (!dd || !dd->ast_node) continue;
                                    const NodeKind pak = dd->ast_node->kind;
                                    if (pak == NodeKind::UsingAliasDecl
                                        || pak == NodeKind::TypedefDecl
                                        || pak == NodeKind::ClassDecl
                                        || dd->kind == DeclKind::Namespace) {
                                        picked = dd;
                                        break;
                                    }
                                }
                                if (!picked) { ok = false; break; }
                                const Node& ad = *picked->ast_node;
                                const NodeKind ak = ad.kind;
                                // Final component AND yields a Type
                                // — fall through, the surrounding
                                // chase loop deals with returning the
                                // Struct.
                                const bool is_last =
                                    (i == cur->children.size() - 1);
                                if (ad.kind == NodeKind::ClassDecl) {
                                    if (picked->introduced_scope) {
                                        const Scope* cs =
                                            picked->introduced_scope;
                                        if (cs->kind != ScopeKind::Class) {
                                            for (const Scope* c :
                                                    cs->children) {
                                                if (c && c->kind
                                                        == ScopeKind::Class) {
                                                    cs = c; break;
                                                }
                                            }
                                        }
                                        step_scope = cs;
                                    } else {
                                        ok = false; break;
                                    }
                                    if (is_last) {
                                        // resolve_class_decl below
                                        // will pick up via the
                                        // class_ast_to_ir_ map.
                                        const Declaration* d2 = picked;
                                        if (!d2 || !d2->ast_node) {
                                            ok = false; break;
                                        }
                                        auto it2 = class_ast_to_ir_.find(
                                            d2->ast_node);
                                        if (it2 != class_ast_to_ir_.end()) {
                                            return a.struct_of(it2->second);
                                        }
                                        ok = false; break;
                                    }
                                } else if (picked->kind == DeclKind::Namespace) {
                                    if (picked->introduced_scope) {
                                        step_scope = picked->introduced_scope;
                                    } else {
                                        ok = false; break;
                                    }
                                } else if (ak == NodeKind::UsingAliasDecl
                                            || ak == NodeKind::TypedefDecl) {
                                    const Node* alias_tgt = nullptr;
                                    if (ak == NodeKind::UsingAliasDecl
                                        && ad.children.size() >= 2) {
                                        alias_tgt = ad.children[1].get();
                                    } else if (ak == NodeKind::TypedefDecl
                                                && ad.children.size() >= 2) {
                                        alias_tgt = ad.children[0].get();
                                    }
                                    if (!alias_tgt) { ok = false; break; }
                                    TypePtr alias_t = lower_type(*alias_tgt);
                                    if (!alias_t
                                        || alias_t->kind != TypeKind::Struct
                                        || !alias_t->class_def
                                        || !alias_t->class_def->ast_back) {
                                        // Non-class alias target —
                                        // give up the chain walk for
                                        // this branch. (Future:
                                        // primitive-typed aliases at
                                        // the leaf could return the
                                        // alias_t directly.)
                                        ok = false; break;
                                    }
                                    if (is_last) return alias_t;
                                    step_scope = st_.scope_for(
                                        alias_t->class_def->ast_back);
                                    if (!step_scope) {
                                        ok = false; break;
                                    }
                                } else {
                                    ok = false; break;
                                }
                            }
                            // Walk didn't return — fall through to the
                            // outer chase loop's remaining logic /
                            // resolve_class_decl. Break out of the
                            // chase loop since we've fully consumed
                            // `cur` here.
                            break;
                        }
                        std::vector<std::string_view> path;
                        bool path_ok = true;
                        if (cur->kind == NodeKind::NameRef) {
                            path.push_back(cur->text);
                        } else {
                            for (const auto& c : cur->children) {
                                if (c->kind != NodeKind::NameRef) {
                                    path_ok = false; break;
                                }
                                path.push_back(c->text);
                            }
                        }
                        if (!path_ok) break;
                        LookupRequest req;
                        req.path = std::move(path);
                        req.from_scope = current_scope_
                            ? current_scope_ : &st_.root();
                        req.kind = LookupKind::Ordinary;
                        LookupResult res = lookup(st_, req);
                        const Declaration* alias = nullptr;
                        if (res.found_any() && !res.is_ambiguous) {
                            for (const Declaration* dd : res.candidates) {
                                if (!dd || !dd->ast_node) continue;
                                if (dd->kind != DeclKind::Type
                                    && dd->kind != DeclKind::TypeAlias) continue;
                                if (!alias_scope_eligible(dd)) continue;
                                const NodeKind ak = dd->ast_node->kind;
                                if (ak == NodeKind::UsingAliasDecl
                                    || ak == NodeKind::TypedefDecl) {
                                    alias = dd;
                                    break;
                                }
                            }
                        }
                        // Fallback when name-based lookup misses
                        // (we may be lowering a substituted body
                        // whose current_scope_ doesn't reach the
                        // alias's namespace): use the resolver-
                        // pinned `resolved_decl` from phase-1
                        // lookup. The NameRef leaf of cur carries
                        // this binding for any non-dependent name.
                        if (!alias && cur->kind == NodeKind::NameRef
                            && cur->resolved_decl
                            && cur->resolved_decl->ast_node) {
                            const Declaration* dd = cur->resolved_decl;
                            const NodeKind ak = dd->ast_node->kind;
                            if ((dd->kind == DeclKind::Type
                                  || dd->kind == DeclKind::TypeAlias)
                                && (ak == NodeKind::UsingAliasDecl
                                     || ak == NodeKind::TypedefDecl)
                                && alias_scope_eligible(dd)) {
                                alias = dd;
                            }
                        }
                        if (!alias) break;
                        const Node& ad = *alias->ast_node;
                        const Node* tgt = nullptr;
                        if (ad.kind == NodeKind::UsingAliasDecl
                            && ad.children.size() >= 2) {
                            tgt = ad.children[1].get();
                        } else if (ad.kind == NodeKind::TypedefDecl
                                   && ad.children.size() >= 2) {
                            tgt = ad.children[0].get();
                        }
                        if (!tgt) break;
                        if (tgt->kind != NodeKind::NameRef
                            && tgt->kind != NodeKind::QualifiedName) {
                            return lower_type(*tgt);
                        }
                        cur = tgt;
                        ++chase;
                    }
                    if (cur != &t) {
                        // Only consume the chase result when the
                        // resolved target actually lowers to a real
                        // type — otherwise fall through so callers
                        // that read class_def-bearing types (e.g.
                        // FieldAccess, the constexpr evaluator)
                        // see the same null they got before the
                        // chase landed.
                        if (TypePtr peeled = lower_type(*cur)) {
                            return peeled;
                        }
                    }
                }
                const Declaration* d = resolve_class_decl(t);
                if (!d || !d->ast_node) return nullptr;
                auto it = class_ast_to_ir_.find(d->ast_node);
                if (it == class_ast_to_ir_.end()) return nullptr;
                return a.struct_of(it->second);
            }
            case NodeKind::TemplateId: {
                // Constant-folded TemplateId post fold_template_arg_constants
                // looks like `TemplateId(NameRef Buf, TemplateArgList(IntegerLit 7))`.
                // Build the canonical spelling `Buf<7>` and match it to
                // the instance ir::Class collected from the registry.
                std::string canonical;
                if (!canonicalize_template_id(t, canonical)) return nullptr;
                for (const auto& cls : module_->classes) {
                    if (cls && cls->name == canonical) {
                        return a.struct_of(cls.get());
                    }
                }
                // Default-arg fallback: `equal_to<>` style — the
                // TemplateArgList is empty (or shorter than the
                // primary's parameter list) but the template's
                // parameters carry defaults. Try rebuilding the
                // canonical name with those defaults filled in and
                // re-search the registry. Matches the instance the
                // batch instantiator created (it ran `build_mapping`
                // which already fills defaults).
                std::string canonical_with_defaults;
                if (canonicalize_template_id_with_defaults(
                        t, canonical_with_defaults)
                    && canonical_with_defaults != canonical) {
                    for (const auto& cls : module_->classes) {
                        if (cls && cls->name == canonical_with_defaults) {
                            return a.struct_of(cls.get());
                        }
                    }
                }
                // Alias-peeled retry: when the canonical didn't
                // match, peel any NameRef/QualifiedName argument
                // through its resolver-pinned using-alias / typedef
                // (mirrors the spec-picker's alias hop) and retry
                // the lookup. Required for `numeric_limits<size_t>`
                // — the typedef `size_t = decltype(sizeof(0))`
                // standard-equivalent to `unsigned long`, and the
                // class registry holds `numeric_limits<unsigned
                // long int>`. Without the peel the lookup misses
                // and downstream calls (`numeric_limits<size_t>::
                // max()`) raise "method not found".
                if (t.children.size() >= 2 && t.children[1]
                    && t.children[1]->kind == NodeKind::TemplateArgList) {
                    auto peel_arg_alias =
                        [](const Node& n) -> const Node* {
                        const Declaration* d = n.resolved_decl;
                        if (!d && n.kind == NodeKind::QualifiedName
                            && !n.children.empty()
                            && n.children.back()) {
                            d = n.children.back()->resolved_decl;
                        }
                        if (!d || !d->ast_node) return nullptr;
                        const Node& ad = *d->ast_node;
                        if (ad.kind == NodeKind::UsingAliasDecl
                            && ad.children.size() >= 2
                            && ad.children[1]) {
                            return ad.children[1].get();
                        }
                        if (ad.kind == NodeKind::TypedefDecl
                            && ad.children.size() >= 2
                            && ad.children[0]) {
                            return ad.children[0].get();
                        }
                        return nullptr;
                    };
                    bool any_peeled = false;
                    Node peeled_tid;
                    peeled_tid.kind = NodeKind::TemplateId;
                    peeled_tid.children.push_back(deep_copy(*t.children[0]));
                    NodePtr peeled_args = std::make_unique<Node>();
                    peeled_args->kind = NodeKind::TemplateArgList;
                    for (const auto& arg : t.children[1]->children) {
                        if (!arg) continue;
                        const Node* peeled = nullptr;
                        if (arg->kind == NodeKind::NameRef
                            || arg->kind == NodeKind::QualifiedName) {
                            const Node* cur = arg.get();
                            for (int depth = 0; depth < 4; ++depth) {
                                const Node* next = peel_arg_alias(*cur);
                                if (!next || next == cur) break;
                                cur = next;
                                peeled = next;
                            }
                            // Decltype(sizeof(X)) → unsigned long.
                            if (peeled
                                && peeled->kind == NodeKind::DecltypeExpr
                                && !peeled->children.empty()
                                && peeled->children[0]
                                && (peeled->children[0]->kind == NodeKind::SizeofExpr
                                     || peeled->children[0]->kind == NodeKind::SizeofType)) {
                                auto bt = std::make_unique<Node>();
                                bt->kind = NodeKind::BuiltinType;
                                bt->keyword_id = KeywordId::Int;
                                bt->type_modifiers =
                                    kTypeModUnsigned | kTypeModLong;
                                peeled_args->children.push_back(std::move(bt));
                                any_peeled = true;
                                continue;
                            }
                        }
                        if (peeled) {
                            peeled_args->children.push_back(deep_copy(*peeled));
                            any_peeled = true;
                        } else {
                            peeled_args->children.push_back(deep_copy(*arg));
                        }
                    }
                    if (any_peeled) {
                        peeled_tid.children.push_back(std::move(peeled_args));
                        std::string canonical_peeled;
                        if (canonicalize_template_id(peeled_tid, canonical_peeled)) {
                            for (const auto& cls : module_->classes) {
                                if (cls && cls->name == canonical_peeled) {
                                    return a.struct_of(cls.get());
                                }
                            }
                            std::string canonical_peeled_def;
                            if (canonicalize_template_id_with_defaults(
                                    peeled_tid, canonical_peeled_def)
                                && canonical_peeled_def != canonical_peeled) {
                                for (const auto& cls : module_->classes) {
                                    if (cls && cls->name == canonical_peeled_def) {
                                        return a.struct_of(cls.get());
                                    }
                                }
                            }
                        }
                    }
                }
                // Alias-template inline expansion (NameRef-headed
                // form): `remove_reference_t<int&>` — the head NameRef
                // points to a `UsingAliasDecl` with a template
                // decl. Substitute the alias body with the
                // TemplateId's args bound to the alias template's
                // params and recursively lower the result. Required
                // for `std::move`'s return type
                // (`remove_reference_t<T>&&`) and any other unqualified
                // alias-template use site.
                if (t.children.size() >= 2
                    && t.children[0]
                    && t.children[0]->kind == NodeKind::NameRef
                    && t.children[0]->resolved_decl
                    && t.children[0]->resolved_decl->ast_node
                    && t.children[0]->resolved_decl->ast_node->kind
                            == NodeKind::UsingAliasDecl
                    && t.children[0]->resolved_decl->template_decl_node) {
                    const Declaration* leaf_decl =
                        t.children[0]->resolved_decl;
                    const Node* tdecl_p =
                        leaf_decl->template_decl_node;
                    if (tdecl_p->kind == NodeKind::TemplateDecl
                        && tdecl_p->children.size() >= 2) {
                        const Node& tdecl = *tdecl_p;
                        const Node& ad = *leaf_decl->ast_node;
                        if (ad.children.size() >= 2
                            && ad.children[1]) {
                            SubstitutionMap mapping;
                            const Node& aparams = *tdecl.children[0];
                            const Node& aargs = *t.children[1];
                            if (aparams.kind == NodeKind::TemplateParamList
                                && aargs.kind == NodeKind::TemplateArgList) {
                                for (std::size_t k = 0;
                                     k < aparams.children.size()
                                        && k < aargs.children.size(); ++k) {
                                    const Node& p = *aparams.children[k];
                                    const Node* nm_node = nullptr;
                                    if (p.kind == NodeKind::TemplateTypeParam
                                        && !p.children.empty()
                                        && p.children[0]->kind == NodeKind::NameRef) {
                                        nm_node = p.children[0].get();
                                    } else if (p.kind == NodeKind::TemplateNonTypeParam
                                               && p.children.size() >= 2
                                               && p.children[1]->kind == NodeKind::NameRef) {
                                        nm_node = p.children[1].get();
                                    }
                                    if (!nm_node) continue;
                                    mapping[nm_node->text] =
                                        aargs.children[k].get();
                                }
                            }
                            SubstitutionResult sr = substitute(
                                *ad.children[1], mapping);
                            if (sr.ok && sr.tree) {
                                if (TypePtr peeled = lower_type(*sr.tree)) {
                                    return peeled;
                                }
                            }
                        }
                    }
                }
                // Alias-template inline expansion at use site.
                // `Cls<X>::alias_template<U>` shape — when the
                // leaf names an alias template, substitute the
                // alias body with U bound from this TemplateId's
                // args AND any outer-class params bound from the
                // QualifiedName head's TemplateId args (the
                // alias body typically references the enclosing
                // class's params). Recursively lowers the
                // substituted target. Required for
                // `allocator_traits<A>::rebind_alloc<U>` and
                // similar member-alias-template use sites.
                if (t.children.size() >= 2
                    && t.children[0]
                    && t.children[0]->kind == NodeKind::QualifiedName) {
                    const Node& head = *t.children[0];
                    if (head.children.size() >= 2
                        && head.children.back()
                        && head.children.back()->kind == NodeKind::NameRef) {
                        const Node& leaf = *head.children.back();
                        const Declaration* leaf_decl = leaf.resolved_decl;
                        if (leaf_decl && leaf_decl->ast_node
                            && leaf_decl->ast_node->kind
                                    == NodeKind::UsingAliasDecl
                            && leaf_decl->template_decl_node) {
                            const Node* tdecl_p =
                                leaf_decl->template_decl_node;
                            if (tdecl_p->kind == NodeKind::TemplateDecl
                                && tdecl_p->children.size() >= 2) {
                                const Node& tdecl = *tdecl_p;
                                const Node& ad = *leaf_decl->ast_node;
                                if (ad.children.size() >= 2
                                    && ad.children[1]) {
                                    SubstitutionMap mapping;
                                    // Outer class-template
                                    // substitution.
                                    if (head.children.size() >= 2
                                        && head.children[0]->kind
                                                == NodeKind::TemplateId
                                        && head.children[0]->children.size() >= 2) {
                                        const Node& outer_tid =
                                            *head.children[0];
                                        const Node* outer_head =
                                            outer_tid.children[0].get();
                                        const Declaration* outer_primary = nullptr;
                                        if (outer_head) {
                                            if (outer_head->kind == NodeKind::NameRef) {
                                                outer_primary = outer_head->resolved_decl;
                                            } else if (outer_head->kind == NodeKind::QualifiedName) {
                                                outer_primary = outer_head->resolved_decl;
                                                if (!outer_primary
                                                    && !outer_head->children.empty()
                                                    && outer_head->children.back()) {
                                                    outer_primary =
                                                        outer_head->children.back()->resolved_decl;
                                                }
                                            }
                                        }
                                        // Fallback: ordinary lookup
                                        // when the resolver didn't
                                        // pin. The outer_head names
                                        // a class template living in
                                        // some namespace scope.
                                        if (!outer_primary
                                            && outer_head
                                            && current_scope_) {
                                            std::vector<std::string_view> path;
                                            bool ok = true;
                                            if (outer_head->kind == NodeKind::NameRef) {
                                                path.push_back(outer_head->text);
                                            } else if (outer_head->kind == NodeKind::QualifiedName) {
                                                for (const auto& c : outer_head->children) {
                                                    if (c->kind != NodeKind::NameRef) { ok = false; break; }
                                                    path.push_back(c->text);
                                                }
                                            } else {
                                                ok = false;
                                            }
                                            if (ok && !path.empty()) {
                                                LookupRequest req;
                                                req.path = std::move(path);
                                                req.from_scope = current_scope_;
                                                req.kind = LookupKind::Ordinary;
                                                LookupResult res = lookup(st_, req);
                                                if (res.found_any()
                                                    && !res.is_ambiguous) {
                                                    for (const Declaration* dd : res.candidates) {
                                                        if (dd && dd->kind == DeclKind::Type
                                                            && dd->template_decl_node) {
                                                            outer_primary = dd;
                                                            break;
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        if (outer_primary
                                            && outer_primary->template_decl_node) {
                                            const Node& otdecl =
                                                *outer_primary->template_decl_node;
                                            if (otdecl.kind == NodeKind::TemplateDecl
                                                && otdecl.children.size() >= 2) {
                                                const Node& oparams =
                                                    *otdecl.children[0];
                                                const Node& oargs =
                                                    *outer_tid.children[1];
                                                if (oparams.kind == NodeKind::TemplateParamList
                                                    && oargs.kind == NodeKind::TemplateArgList) {
                                                    for (std::size_t k = 0;
                                                         k < oparams.children.size()
                                                            && k < oargs.children.size(); ++k) {
                                                        const Node& p = *oparams.children[k];
                                                        const Node* nm_node = nullptr;
                                                        if (p.kind == NodeKind::TemplateTypeParam
                                                            && !p.children.empty()
                                                            && p.children[0]->kind == NodeKind::NameRef) {
                                                            nm_node = p.children[0].get();
                                                        } else if (p.kind == NodeKind::TemplateNonTypeParam
                                                                   && p.children.size() >= 2
                                                                   && p.children[1]->kind == NodeKind::NameRef) {
                                                            nm_node = p.children[1].get();
                                                        }
                                                        if (!nm_node) continue;
                                                        mapping[nm_node->text] =
                                                            oargs.children[k].get();
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    // Alias-template own params.
                                    const Node& aparams = *tdecl.children[0];
                                    const Node& aargs = *t.children[1];
                                    if (aparams.kind == NodeKind::TemplateParamList
                                        && aargs.kind == NodeKind::TemplateArgList) {
                                        for (std::size_t k = 0;
                                             k < aparams.children.size()
                                                && k < aargs.children.size(); ++k) {
                                            const Node& p = *aparams.children[k];
                                            const Node* nm_node = nullptr;
                                            if (p.kind == NodeKind::TemplateTypeParam
                                                && !p.children.empty()
                                                && p.children[0]->kind == NodeKind::NameRef) {
                                                nm_node = p.children[0].get();
                                            } else if (p.kind == NodeKind::TemplateNonTypeParam
                                                       && p.children.size() >= 2
                                                       && p.children[1]->kind == NodeKind::NameRef) {
                                                nm_node = p.children[1].get();
                                            }
                                            if (!nm_node) continue;
                                            mapping[nm_node->text] =
                                                aargs.children[k].get();
                                        }
                                    }
                                    SubstitutionPackMap empty_packs;
                                    SubstitutionResult sub =
                                        substitute(*ad.children[1],
                                                    mapping, empty_packs);
                                    std::fprintf(stderr, "  substitute ok=%d tree.kind=%d mapping_size=%zu\n",
                                        sub.ok?1:0,
                                        sub.tree?(int)sub.tree->kind:-1,
                                        mapping.size());
                                    if (sub.ok && sub.tree) {
                                        return lower_type(*sub.tree);
                                    }
                                }
                            }
                        }
                    }
                }
                return nullptr;
            }
            default:
                return nullptr;
        }
    }

    // Build a canonical "Name<arg, arg, …>" string for a TemplateId
    // whose args have already been folded to literals (or NameRef
    // type-name leaves). Returns false on a shape we don't recognise.
    // Locate the template Declaration backing a TemplateId's head.
    // Returns the head Declaration's `template_decl_node` (the
    // `TemplateDecl` AST node) when the head is resolved to a class
    // template, or nullptr otherwise. Used by the default-arg-fill
    // canonical path so `equal_to<>` can pick up the template's
    // declared default(s) and match the instance the batch
    // instantiator stored under the defaults-filled name.
    const Node* template_decl_of_head(const Node& head) {
        const Node* leaf = nullptr;
        if (head.kind == NodeKind::NameRef) leaf = &head;
        else if (head.kind == NodeKind::QualifiedName
                 && !head.children.empty()
                 && head.children.back()->kind == NodeKind::NameRef) {
            leaf = head.children.back().get();
        }
        if (!leaf) return nullptr;
        const Declaration* d = leaf->resolved_decl;
        if (!d) return nullptr;
        if (d->kind != DeclKind::Type) return nullptr;
        return d->template_decl_node;
    }

    bool canonicalize_template_id_with_defaults(const Node& tid,
                                                 std::string& out) {
        if (tid.children.size() < 2) return false;
        const Node* tdecl = template_decl_of_head(*tid.children[0]);
        if (!tdecl) return false;
        if (tdecl->kind != NodeKind::TemplateDecl
            || tdecl->children.empty()) return false;
        const Node& params = *tdecl->children[0];
        if (params.kind != NodeKind::TemplateParamList) return false;
        const Node& args = *tid.children[1];
        if (args.kind != NodeKind::TemplateArgList) return false;
        // Spell head first (re-using the leading branch of
        // canonicalize_template_id so the qualified-vs-unqualified
        // handling stays consistent).
        const Node& head = *tid.children[0];
        if (head.kind == NodeKind::NameRef) {
            out.append(head.text.data(), head.text.size());
        } else if (head.kind == NodeKind::QualifiedName
                   && !head.children.empty()
                   && head.children.back()->kind == NodeKind::NameRef) {
            const Node& leaf = *head.children.back();
            out.append(leaf.text.data(), leaf.text.size());
        } else {
            return false;
        }
        out.push_back('<');
        const std::size_t n_params = params.children.size();
        const std::size_t n_args = args.children.size();
        if (n_args > n_params) return false;
        for (std::size_t i = 0; i < n_params; ++i) {
            if (i > 0) out.append(", ");
            const Node& p = *params.children[i];
            if (i < n_args) {
                if (!spell_arg(*args.children[i], out)) return false;
            } else {
                // Missing trailing arg — pull from the param's default.
                // TemplateTypeParam layout: (NameRef, [default-type]?).
                // TemplateNonTypeParam layout: (Type, NameRef,
                // [default-expr]?).
                const Node* default_node = nullptr;
                if (p.kind == NodeKind::TemplateTypeParam
                    && p.children.size() >= 2) {
                    default_node = p.children[1].get();
                } else if (p.kind == NodeKind::TemplateNonTypeParam
                           && p.children.size() >= 3) {
                    default_node = p.children[2].get();
                }
                if (!default_node) return false;
                if (!spell_arg(*default_node, out)) return false;
            }
        }
        out.push_back('>');
        return true;
    }

    bool canonicalize_template_id(const Node& tid, std::string& out) {
        return canonicalize_template_id(tid, out, /*preserve_ns=*/false);
    }
    bool canonicalize_template_id(const Node& tid, std::string& out,
                                   bool preserve_ns) {
        if (tid.children.size() < 2) return false;
        const Node& head = *tid.children[0];
        if (head.kind == NodeKind::NameRef) {
            out.append(head.text.data(), head.text.size());
        } else if (head.kind == NodeKind::QualifiedName
                   && !head.children.empty()
                   && head.children.back()->kind == NodeKind::NameRef) {
            // `Outer<args>::Inner` member-template use: spell the
            // qualifier's primary template name (`Outer::Inner`)
            // rather than the instance-mangled form. The
            // instantiator's member-template canonicalisation uses
            // the PRIMARY's enclosing class name as the prefix, so
            // the lookup names line up. Namespace-qualified shapes
            // (`std::less<int>`) keep spelling just the leaf —
            // EXCEPT when `preserve_ns` is on, which mirrors the
            // instantiator's spelling for nested TemplateId args:
            // `allocator_traits<std::allocator<int>>` is registered
            // with the `std::` prefix on the inner arg.
            if (head.children.size() >= 2
                && head.children[0]->kind == NodeKind::TemplateId
                && !head.children[0]->children.empty()
                && head.children[0]->children[0]
                && head.children[0]->children[0]->kind
                        == NodeKind::NameRef) {
                const Node& outer_name =
                    *head.children[0]->children[0];
                out.append(outer_name.text.data(),
                            outer_name.text.size());
                out += "::";
            } else if (preserve_ns) {
                // Walk all prefix NameRefs (the namespace
                // segments) before the leaf.
                for (std::size_t i = 0; i + 1 < head.children.size(); ++i) {
                    const auto& c = head.children[i];
                    if (!c || c->kind != NodeKind::NameRef) {
                        return false;
                    }
                    out.append(c->text.data(), c->text.size());
                    out += "::";
                }
            }
            const Node& leaf = *head.children.back();
            out.append(leaf.text.data(), leaf.text.size());
        } else {
            return false;
        }
        out.push_back('<');
        const Node& args = *tid.children[1];
        if (args.kind != NodeKind::TemplateArgList) return false;
        for (std::size_t i = 0; i < args.children.size(); ++i) {
            if (i > 0) out.append(", ");
            if (!spell_arg(*args.children[i], out)) return false;
        }
        out.push_back('>');
        return true;
    }

    bool spell_arg(const Node& a, std::string& out) {
        switch (a.kind) {
            case NodeKind::IntegerLit:
                out += std::to_string(a.int_value);
                return true;
            case NodeKind::BoolLit:
                out += (a.int_value != 0) ? "true" : "false";
                return true;
            case NodeKind::NameRef:
                out.append(a.text.data(), a.text.size());
                return true;
            case NodeKind::QualifiedName: {
                for (std::size_t i = 0; i < a.children.size(); ++i) {
                    if (i > 0) out.append("::");
                    if (!spell_arg(*a.children[i], out)) return false;
                }
                return true;
            }
            case NodeKind::BuiltinType: {
                // Mirror `instantiate.cpp`'s `spell` for BuiltinType
                // so canonical names line up. `long` as a template
                // arg arrives as `BuiltinType(Int, kTypeModLong)`
                // and must spell as `long int`, not `int`.
                const std::uint8_t m = a.type_modifiers;
                if (m == 0) {
                    switch (a.keyword_id) {
                        case KeywordId::Void:    out += "void";   return true;
                        case KeywordId::Bool:    out += "bool";   return true;
                        case KeywordId::Int:     out += "int";    return true;
                        case KeywordId::Char:    out += "char";   return true;
                        case KeywordId::Float:   out += "float";  return true;
                        case KeywordId::Double:  out += "double"; return true;
                        case KeywordId::Long:    out += "long";   return true;
                        case KeywordId::Short:   out += "short";  return true;
                        case KeywordId::Auto:    out += "auto";   return true;
                        default:                 return false;
                    }
                }
                bool first = true;
                auto emit = [&](std::string_view s) {
                    if (!first) out += ' ';
                    out.append(s.data(), s.size());
                    first = false;
                };
                if (m & kTypeModUnsigned) emit("unsigned");
                else if (m & kTypeModSigned) emit("signed");
                if (m & kTypeModShort) emit("short");
                if (m & kTypeModLongLong) emit("long long");
                else if (m & kTypeModLong) emit("long");
                std::string_view kw;
                switch (a.keyword_id) {
                    case KeywordId::Void:    kw = "void";   break;
                    case KeywordId::Bool:    kw = "bool";   break;
                    case KeywordId::Int:     kw = "int";    break;
                    case KeywordId::Char:    kw = "char";   break;
                    case KeywordId::Float:   kw = "float";  break;
                    case KeywordId::Double:  kw = "double"; break;
                    case KeywordId::Long:    kw = "long";   break;
                    case KeywordId::Short:   kw = "short";  break;
                    case KeywordId::Auto:    kw = "auto";   break;
                    default:                 return false;
                }
                emit(kw);
                return true;
            }
            case NodeKind::PointerType:
                if (a.children.empty()) return false;
                if (!spell_arg(*a.children[0], out)) return false;
                out += "*";
                return true;
            case NodeKind::ReferenceType:
                if (a.children.empty()) return false;
                if (!spell_arg(*a.children[0], out)) return false;
                out += "&";
                return true;
            case NodeKind::TemplateId:
                // Nested TemplateId arg: preserve any namespace
                // prefix on its head so canonical names match the
                // instantiator's spelling (which always preserves
                // `std::`). Without this,
                // `allocator_traits<std::allocator<int>>` would
                // build a canonical that strips the inner
                // `std::` and miss the registered instance.
                return canonicalize_template_id(a, out, /*preserve_ns=*/true);
            default:
                return false;
        }
    }

    const Declaration* resolve_class_decl(const Node& name) {
        // Unqualified NameRef: walk the scope chain ourselves so a
        // class scope's ctor declarations (registered under the
        // class's own name by `register_ctor_or_dtor`) don't shadow
        // the class type itself living in the enclosing scope. The
        // method-body case is the trigger — `current_scope_` is the
        // method's Function scope, `walk_chain` stops at the inner
        // class scope on the ctor hit, and the type-filter then
        // finds nothing. Mirrors the injected-class-name lookup
        // semantics of [class.pre]/2 at the type-resolution layer
        // without registering a second Declaration in class_scope
        // (which would re-enter the template instantiator for self-
        // referential template bodies and never terminate).
        //
        // Forward + body redeclaration handling: when a class is
        // first forward-declared (`class S;`) and later defined
        // (`class S { … };`) in the same scope, both create
        // separate Declarations sharing the same name. Pick the
        // body-bearing one so downstream `Class::fields` /
        // `find_method` walks see the full member set. Without
        // this, friend bodies referencing class fields (`a.v` on
        // an `S` operand) fail field lookup when the forward Decl
        // (empty class scope) wins the find_direct bucket race.
        auto has_class_body = [](const Declaration* d) -> bool {
            if (!d || !d->ast_node) return false;
            if (d->ast_node->kind != NodeKind::ClassDecl) return false;
            for (const auto& c : d->ast_node->children) {
                if (c && c->kind == NodeKind::ClassBody) return true;
            }
            return false;
        };
        auto pick_best_class = [&](const std::vector<Declaration*>& hits)
                                  -> const Declaration* {
            const Declaration* fallback = nullptr;
            for (const Declaration* d : hits) {
                if (d->kind != DeclKind::Type
                    || !d->ast_node
                    || d->ast_node->kind != NodeKind::ClassDecl) continue;
                if (has_class_body(d)) return d;
                if (!fallback) fallback = d;
            }
            return fallback;
        };
        if (name.kind == NodeKind::NameRef) {
            const std::string_view nm = name.text;
            for (const Scope* s = current_scope_ ? current_scope_ : &st_.root();
                 s; s = s->parent) {
                const auto* hit = s->find_direct(nm);
                if (!hit) continue;
                if (const Declaration* d = pick_best_class(*hit)) return d;
                // Non-type hit at this scope — keep walking upward.
            }
            // Scope-chain fallback when the name isn't reachable from
            // the current scope (e.g. `std::strong_ordering` NameRef
            // appearing as the deduced type of a local in `main`,
            // where unqualified `strong_ordering` doesn't resolve).
            // The resolver pinned `resolved_decl` at phase-1 lookup
            // through the original qualified-name expression — trust
            // it. Two flavours:
            //   * pinned at the class Type Decl → use as-is, but
            //     prefer the body-bearing sibling if forward.
            //   * pinned at a ctor Function whose `owning_scope` is
            //     a Class (the in-class ctor declaration). The
            //     resolver sometimes lands on a same-named ctor
            //     when both the class type and its ctor share the
            //     identifier. Step out to the owning class scope's
            //     owning_decl which IS the class Type Decl.
            if (name.resolved_decl
                && name.resolved_decl->ast_node) {
                const Declaration* d = name.resolved_decl;
                if (d->kind == DeclKind::Function
                    && d->owning_scope
                    && d->owning_scope->kind == ScopeKind::Class
                    && d->owning_scope->owning_decl) {
                    const Declaration* owner =
                        d->owning_scope->owning_decl;
                    if (owner->kind == DeclKind::Type
                        && owner->ast_node
                        && owner->ast_node->kind
                            == NodeKind::ClassDecl) {
                        if (has_class_body(owner)) return owner;
                        if (owner->owning_scope) {
                            const auto* hit =
                                owner->owning_scope->find_direct(
                                    name.text);
                            if (hit) {
                                if (const Declaration* better =
                                        pick_best_class(*hit)) {
                                    return better;
                                }
                            }
                        }
                        return owner;
                    }
                }
                if (d->kind == DeclKind::Type
                    && d->ast_node->kind == NodeKind::ClassDecl) {
                    if (has_class_body(d)) return d;
                    if (d->owning_scope) {
                        const auto* hit =
                            d->owning_scope->find_direct(name.text);
                        if (hit) {
                            if (const Declaration* better =
                                    pick_best_class(*hit)) {
                                return better;
                            }
                        }
                    }
                    return d;
                }
            }
            return nullptr;
        }
        std::vector<std::string_view> path;
        if (name.kind == NodeKind::QualifiedName) {
            for (const auto& c : name.children) {
                if (c->kind != NodeKind::NameRef) return nullptr;
                path.push_back(c->text);
            }
        } else {
            return nullptr;
        }
        LookupRequest req;
        req.path = std::move(path);
        req.from_scope = current_scope_ ? current_scope_ : &st_.root();
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st_, req);
        if (!res.found_any() || res.is_ambiguous) return nullptr;
        std::vector<Declaration*> hits;
        hits.reserve(res.candidates.size());
        for (const Declaration* d : res.candidates) {
            hits.push_back(const_cast<Declaration*>(d));
        }
        return pick_best_class(hits);
    }

    // =========================================================================
    // Statement / expression lowering
    // =========================================================================

    // Walk `cond` and replace each `NameRef` whose `resolved_decl`
    // is a `DeclKind::Variable` with `is_constexpr` set by a deep
    // copy of the initializer expression. Used to pre-fold local
    // constexpr references inside in-body `static_assert`
    // conditions — compile-time evaluation runs outside the
    // function's flow, so a `VarRef` to a runtime local would read
    // an uninitialised slot. The substitution is shallow on the
    // initializer side: if the initializer itself references
    // further constexpr locals, we recurse after the replacement.
    void substitute_constexpr_locals(Node& cond) {
        std::unordered_set<const Declaration*> in_progress;
        substitute_constexpr_locals_impl(cond, in_progress);
    }
    // Visited-set guard prevents runaway recursion when a constexpr
    // local's initializer references another (already-being-expanded)
    // constexpr local — e.g. `constexpr auto begin = sv.begin();
    // static_assert(*begin == 'a');` where the chain through `sv`'s
    // init repeatedly re-enters through the same Declaration*.
    void substitute_constexpr_locals_impl(
        Node& cond,
        std::unordered_set<const Declaration*>& in_progress) {
        for (auto& c : cond.children) {
            if (c) substitute_constexpr_locals_impl(*c, in_progress);
        }
        if (cond.kind != NodeKind::NameRef) return;
        const Declaration* d = cond.resolved_decl;
        if (!d) return;
        if (d->kind != DeclKind::Variable) return;
        if (!d->ast_node) return;
        if (in_progress.count(d)) return;
        // The Declaration's `ast_node` points at the inner VarDecl
        // (the DeclModifierList wrapper is unwrapped by
        // scope_builder before the registration_target is set).
        // VarDecl shape: [Type, NameRef, init?]. We need the init.
        const Node* vd = d->ast_node;
        const Node* init = nullptr;
        if (vd->kind == NodeKind::VarDecl && vd->children.size() >= 3
            && vd->children[2]) {
            init = vd->children[2].get();
        }
        if (!init) return;
        // Accept `constexpr` variables outright. For non-`constexpr`
        // locals, also accept `const T x = …` when the type carries a
        // `const` qualifier — the standard makes a const-qualified
        // integral or class-typed variable initialised with a constant
        // expression itself a constant expression, and we rely on the
        // recursive substitution to fold whatever sub-expressions the
        // init refers to. Without this, in-body `const X x{…};
        // static_assert(x == …);` patterns trip the interpreter's
        // "uninitialised variable" guard.
        if (!d->is_constexpr) {
            const Node* ty = vd->children.empty() ? nullptr
                                                  : vd->children[0].get();
            bool type_is_const = false;
            if (ty && ty->kind == NodeKind::QualifiedType
                && ty->keyword_id == KeywordId::Const) {
                type_is_const = true;
            }
            if (!type_is_const) return;
        }
        NodePtr replacement;
        // Brace-init shape (`Type name{args}`) — the init slot is a
        // raw `InitList`, which isn't a stand-alone expression. Wrap
        // it back into a `CallExpr(Type, InitList)` so downstream
        // lowering routes through the class-construct path. Single-
        // element copy-init (`Type p{Type{…}}` after auto-deduction)
        // is a special case: the element itself is the value, so
        // unwrap and forward it as the replacement.
        if (init->kind == NodeKind::InitList) {
            // Single-element direct-list-init: `T x{Y}`. In C++17 this
            // is copy-init when Y's type matches T (or converts to it),
            // and aggregate-init filling T's first field when it
            // doesn't. We can't ask the type system here, so use a
            // syntactic heuristic — a literal in the element slot is
            // almost always aggregate init (`Wrap w{5}` filling `.a`),
            // while a non-literal expression is almost always copy
            // init (`auto md{July/15}`, `auto p{Pair{3,4}}`,
            // `auto q = f()`). For literals, keep the aggregate
            // wrapping; for any other shape, forward the element
            // directly. The aggregate-vs-copy distinction matters
            // because the wrapper changes the `.member` lookup target.
            auto is_literal_kind = [](NodeKind k) {
                return k == NodeKind::IntegerLit
                    || k == NodeKind::FloatLit
                    || k == NodeKind::CharLit
                    || k == NodeKind::StringLit
                    || k == NodeKind::BoolLit
                    || k == NodeKind::NullPtrLit;
            };
            const Node* single_copy = nullptr;
            if (init->children.size() == 1 && init->children[0]
                && !is_literal_kind(init->children[0]->kind)) {
                single_copy = init->children[0].get();
            }
            // Array-typed variable (`constexpr int arr[] = {…}`) and
            // `std::initializer_list<T>` constexpr locals — the
            // InitList itself is the value. We forward the InitList
            // unchanged so the subscript / member-call shortcuts in
            // `lower_subscript_expr` and `lower_call_expr` can read
            // elements / `.size()` directly. Wrapping into
            // `CallExpr(Type, InitList)` would just bury the shape
            // further from those shortcuts.
            const Node& var_ty = *vd->children[0];
            const bool var_is_array = (var_ty.kind == NodeKind::ArrayType);
            const bool var_is_init_list =
                var_ty.kind == NodeKind::TemplateId
                && !var_ty.children.empty()
                && var_ty.children[0]
                && var_ty.children[0]->kind == NodeKind::NameRef
                && var_ty.children[0]->text == "initializer_list";
            if (single_copy) {
                replacement = deep_copy(*single_copy);
            } else if (var_is_array || var_is_init_list) {
                replacement = deep_copy(*init);
            } else {
                replacement = std::make_unique<Node>();
                replacement->kind = NodeKind::CallExpr;
                replacement->start_loc = init->start_loc;
                replacement->end_loc = init->end_loc;
                replacement->children.push_back(deep_copy(*vd->children[0]));
                replacement->children.push_back(deep_copy(*init));
            }
        } else {
            replacement = deep_copy(*init);
        }
        in_progress.insert(d);
        substitute_constexpr_locals_impl(*replacement, in_progress);
        in_progress.erase(d);
        // Swap-in: replace `cond`'s fields with `replacement`'s.
        // We can't reseat the unique_ptr from inside the callee
        // (the parent owns it), so move-assign the contents.
        cond = std::move(*replacement);
    }

    IrNodePtr lower_stmt(const Node& n) {
        Scope* saved = current_scope_;
        if (Scope* s = st_.scope_for(&n)) current_scope_ = s;
        IrNodePtr out;
        switch (n.kind) {
            case NodeKind::Block:        out = lower_block(n); break;
            case NodeKind::IfStmt:       out = lower_if(n); break;
            case NodeKind::WhileStmt:    out = lower_while(n); break;
            case NodeKind::ForStmt:      out = lower_for(n); break;
            case NodeKind::ReturnStmt:   out = lower_return(n); break;
            case NodeKind::BreakStmt:    out = lower_break(n); break;
            case NodeKind::ContinueStmt: out = lower_continue(n); break;
            case NodeKind::GotoStmt:     out = lower_goto(n); break;
            case NodeKind::LabelStmt:    out = lower_label(n); break;
            case NodeKind::TryStmt:      out = lower_try(n); break;
            case NodeKind::ExprStmt:     out = lower_expr_stmt(n); break;
            case NodeKind::VarDecl:      out = lower_var_decl(n); break;
            case NodeKind::DeclModifierList: {
                // In-body modified declaration — `static int x;`,
                // `constexpr int _42 = ...;`, etc. The wrapper is
                // produced by `decl-modifier` when it fires inside
                // a function Block. Lower the wrapped decl directly;
                // modifiers we care about for compile-time semantics
                // (constexpr / static / consteval) are tracked
                // separately via the inner Variable's flags or via
                // the constexpr-local init map. Lifetime / dtor
                // behaviour is unchanged.
                const Node* w = nullptr;
                if (!n.children.empty()) {
                    for (std::size_t k = n.children.size(); k > 0; --k) {
                        if (n.children[k - 1]
                            && n.children[k - 1]->kind != NodeKind::TokenKw) {
                            w = n.children[k - 1].get();
                            break;
                        }
                    }
                }
                if (w) {
                    out = lower_stmt(*w);
                } else {
                    out = make_node(IrKind::Block, n);
                }
                break;
            }
            case NodeKind::StructuredBindingDecl:
                out = lower_structured_binding_decl(n); break;
            case NodeKind::StaticAssertDecl: {
                // `static_assert` inside a function body. Collect it
                // into `module_->static_asserts` so the compile-time
                // check still fires, and emit a no-op IR Block for
                // the runtime — `static_assert`'s operand is an
                // unevaluated operand per [dcl.pre]/11, no side
                // effects to execute. The condition's lookups
                // resolve through `current_scope_` (the enclosing
                // Block's scope), matching how top-level
                // `static_assert`s capture their declaration scope.
                //
                // Local constexpr variables referenced inside the
                // condition need to be folded to their initializers
                // before lowering — the compile-time evaluator runs
                // outside main()'s flow and can't read a runtime
                // local's storage. Clone the condition AST and
                // substitute every `NameRef` whose `resolved_decl`
                // is a `DeclKind::Variable` marked `is_constexpr`
                // with a deep copy of its initializer expression.
                if (!n.children.empty() && n.children[0]) {
                    NodePtr cond_clone = deep_copy(*n.children[0]);
                    substitute_constexpr_locals(*cond_clone);
                    StaticAssert sa;
                    sa.loc = n.start_loc;
                    sa.ast_back = &n;
                    sa.cond = to_rvalue(lower_expr(*cond_clone));
                    if (n.children.size() >= 2 && n.children[1]
                        && n.children[1]->kind == NodeKind::StringLit) {
                        sa.message = n.children[1]->text;
                    }
                    module_->static_asserts.push_back(std::move(sa));
                }
                out = make_node(IrKind::Block, n);
                break;
            }
            case NodeKind::TypedefDecl:
            case NodeKind::UsingAliasDecl:
                // Type aliases declared inside a function body have no
                // runtime effect — the alias is consumed by name
                // lookup / scope. Emit an empty Block so lowering
                // moves on; semantics already registered the alias.
                out = make_node(IrKind::Block, n);
                break;
            default:
                out = placeholder(n, "unsupported statement kind");
                break;
        }
        current_scope_ = saved;
        return out;
    }

    IrNodePtr lower_block(const Node& n) {
        auto out = make_node(IrKind::Block, n);
        block_locals_.emplace_back();
        for (const auto& c : n.children) {
            if (c) out->children.push_back(lower_stmt(*c));
        }
        // Scope-exit dtor calls — reverse declaration order. Lives in
        // `cleanup`, not in `children`: the interpreter's Block evaluator
        // runs `cleanup` on every exit path (normal completion, Return,
        // Break, Continue — and Throw / Goto once those land) so RAII
        // unwinding is uniform across flow statuses without each jump
        // needing to inline its own cleanup sequence.
        auto& locals = block_locals_.back();
        for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
            if (auto dtor = emit_local_dtor_call(*it, n)) {
                out->cleanup.push_back(std::move(dtor));
            }
        }
        block_locals_.pop_back();
        return out;
    }

    IrNodePtr lower_if(const Node& n) {
        if (n.children.size() < 2) return placeholder(n, "if missing parts");
        auto out = make_node(IrKind::If, n);
        out->children.push_back(to_rvalue(lower_expr(*n.children[0])));
        out->children.push_back(lower_stmt(*n.children[1]));
        if (n.children.size() >= 3 && n.children[2]) {
            out->children.push_back(lower_stmt(*n.children[2]));
        }
        return out;
    }

    IrNodePtr lower_while(const Node& n) {
        if (n.children.size() < 2) return placeholder(n, "while missing parts");
        auto out = make_node(IrKind::While, n);
        out->children.push_back(to_rvalue(lower_expr(*n.children[0])));
        out->children.push_back(lower_stmt(*n.children[1]));
        return out;
    }

    IrNodePtr lower_for(const Node& n) {
        if (n.children.size() < 4) return placeholder(n, "for missing parts");
        // Push a synthetic frame so `for (T x = …; …;) { … }` scopes x
        // to the for-stmt rather than leaking it to the enclosing
        // block. If the init declares a destructible local, this
        // frame catches it; the enclosing wrap-Block emits its dtor
        // when the For exits (normally or via break).
        block_locals_.emplace_back();
        auto for_node = make_node(IrKind::For, n);
        for_node->children.push_back(lower_for_init(*n.children[0]));
        const Node& cond_ast = *n.children[1];
        const Node* cond_expr = &cond_ast;
        if (cond_ast.kind == NodeKind::ExprStmt && !cond_ast.children.empty()) {
            cond_expr = cond_ast.children[0].get();
        }
        for_node->children.push_back(to_rvalue(lower_expr(*cond_expr)));
        // Iter slot: a comma-separated post-iter
        // (`for (; cond; ++i, ++j)`) parses as `CommaExpr(++i, ++j)`.
        // The standard semantics is "evaluate each for-side-effect,
        // discard the result", so lower as a `Block` of ExprStmts
        // (no rvalue read on intermediate operands) rather than
        // wrapping in `to_rvalue` (which the Block kind doesn't
        // satisfy).
        const Node& iter_ast = *n.children[2];
        if (iter_ast.kind == NodeKind::CommaExpr) {
            auto iter_block = make_node(IrKind::Block, iter_ast);
            for (const auto& e : iter_ast.children) {
                if (!e) continue;
                IrNodePtr ir = lower_expr(*e);
                if (!ir) continue;
                auto stmt = make_node(IrKind::ExprStmt, *e);
                stmt->children.push_back(std::move(ir));
                iter_block->children.push_back(std::move(stmt));
            }
            for_node->children.push_back(std::move(iter_block));
        } else {
            for_node->children.push_back(to_rvalue(lower_expr(iter_ast)));
        }
        for_node->children.push_back(lower_stmt(*n.children[3]));

        auto& init_frame = block_locals_.back();
        if (init_frame.empty()) {
            block_locals_.pop_back();
            return for_node;
        }
        // Wrap-Block scopes the for-init local to the for-statement.
        // The dtor goes into the wrap's `cleanup`, so it fires whether
        // the For exits normally, via break, or propagates Return out.
        auto wrap = make_node(IrKind::Block, n);
        wrap->children.push_back(std::move(for_node));
        for (auto it = init_frame.rbegin(); it != init_frame.rend(); ++it) {
            if (auto dtor = emit_local_dtor_call(*it, n)) {
                wrap->cleanup.push_back(std::move(dtor));
            }
        }
        block_locals_.pop_back();
        return wrap;
    }

    // Break / continue / return jump nodes are emitted bare. RAII
    // cleanup for any frames they unwind through is handled at
    // runtime: each Block on the propagation path runs its own
    // `cleanup` before passing the flow status up. The lowerer no
    // longer needs to know which frames a jump traverses.
    IrNodePtr lower_break(const Node& n) {
        return make_node(IrKind::Break, n);
    }

    IrNodePtr lower_continue(const Node& n) {
        return make_node(IrKind::Continue, n);
    }

    // `goto LABEL ;` → IrKind::Goto with `label_name` set. The AST
    // shape is `GotoStmt(NameRef LABEL)`. If the label child is
    // missing or shaped wrong we still emit a Goto with an empty
    // label name — the interpreter never matches it and propagates
    // out of every Block, terminating evaluation with a clean
    // "label not found" diagnostic at the top.
    IrNodePtr lower_goto(const Node& n) {
        auto out = make_node(IrKind::Goto, n);
        if (!n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::NameRef) {
            out->label_name = n.children[0]->text;
        }
        return out;
    }

    // `LABEL: stmt` → IrKind::Label with `label_name` set and the
    // wrapped statement as its child. AST shape is
    // `LabelStmt(NameRef LABEL, Stmt body)`. Executing the Label at
    // runtime simply runs `body`; the label itself is a marker the
    // enclosing Block targets when dispatching a Goto.
    IrNodePtr lower_label(const Node& n) {
        auto out = make_node(IrKind::Label, n);
        if (!n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::NameRef) {
            out->label_name = n.children[0]->text;
        }
        if (n.children.size() >= 2 && n.children[1]) {
            out->children.push_back(lower_stmt(*n.children[1]));
        }
        return out;
    }

    // Strip top-level Reference from a catch-clause type so the
    // host-side matcher compares against the bare underlying type.
    // `catch (const T&)` matches the same set of thrown objects as
    // `catch (T)`; the cv-qualifier doesn't survive `lower_type`
    // either (we don't model cv on IR types yet).
    TypePtr unwrap_for_match(TypePtr t) const {
        while (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t;
    }

    // Resolve the Class* a catch-type refers to so the runtime can
    // walk the is-public-base-of relation. For `catch (Base& b)`
    // the unwrapped type is `Struct(Base)`; for `catch (Base* b)`
    // it's `Pointer(Struct(Base))` and we still want Base's Class*.
    Class* class_of_catch_type(const TypePtr& t) const {
        if (!t) return nullptr;
        const Type* probe = t;
        if (probe->kind == TypeKind::Pointer && probe->pointee) {
            probe = probe->pointee;
        }
        if (probe->kind == TypeKind::Struct) return probe->class_def;
        return nullptr;
    }

    IrNodePtr lower_try(const Node& n) {
        // AST shape: TryStmt(MemInitList? body CatchClause+). The
        // mem-init list only shows up for ctor function-try-blocks;
        // when present we drop it for now (ctor mem-init semantics
        // under try is a later refinement). Body is the first
        // non-MemInitList child; remaining children are catch clauses.
        auto out = make_node(IrKind::Try, n);
        std::size_t idx = 0;
        if (idx < n.children.size() && n.children[idx]
            && n.children[idx]->kind == NodeKind::MemInitList) {
            ++idx;
        }
        if (idx < n.children.size() && n.children[idx]) {
            out->children.push_back(lower_stmt(*n.children[idx]));
            ++idx;
        } else {
            out->children.push_back(make_node(IrKind::Block, n));
        }
        for (; idx < n.children.size(); ++idx) {
            const Node* cc = n.children[idx].get();
            if (!cc || cc->kind != NodeKind::CatchClause) continue;
            out->children.push_back(lower_catch_clause(*cc));
        }
        return out;
    }

    IrNodePtr lower_catch_clause(const Node& n) {
        auto out = make_node(IrKind::Catch, n);
        // Wildcard form `catch(...)`: parser tags the CatchClause node
        // with `punct_id == Ellipsis` and the only child is the body.
        const bool wildcard = (n.punct_id == PunctuatorId::Ellipsis);
        std::size_t body_idx = 0;
        if (!wildcard && !n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::ParamDecl) {
            const Node& pd = *n.children[0];
            // Param shape: [Type, NameRef?]. Name is optional —
            // `catch (const E&)` declares the handler param without a
            // binding name, in which case we still need the type for
            // matching but no Variable.
            TypePtr full_t = nullptr;
            if (!pd.children.empty() && pd.children[0]) {
                full_t = lower_type(*pd.children[0]);
            }
            out->type = unwrap_for_match(full_t);
            out->class_ref = class_of_catch_type(out->type);
            if (pd.children.size() >= 2 && pd.children[1]
                && pd.children[1]->kind == NodeKind::NameRef) {
                auto v = std::make_unique<Variable>();
                v->name = pd.children[1]->text;
                // Keep the declared type (Reference and all) so the
                // interpreter binds by-ref through the existing
                // Reference-auto-deref machinery. The handler's stable
                // storage lives in `Interpreter::exception_storage_`
                // for the duration of the handler body; the binding's
                // env slot stores `Value{Reference, Value*=&storage}`.
                v->type = full_t;
                v->start_loc = pd.start_loc;
                v->ast_back = &pd;
                Variable* v_ptr = v.get();
                out->var_ref = v_ptr;
                param_decl_map_.emplace(&pd, v_ptr);
                current_fn_->locals.push_back(std::move(v));
                // Register in var_map_ so NameRefs inside the handler
                // body resolve to this Variable. The scope-builder
                // already declared the handler param as a Variable
                // Declaration in the CatchClause's scope; we find it
                // by walking that scope's direct entries.
                if (Scope* catch_scope = st_.scope_for(&n)) {
                    const auto* decls = catch_scope->find_direct(
                        pd.children[1]->text);
                    if (decls) {
                        for (Declaration* d : *decls) {
                            if (d->ast_node == &pd) {
                                var_map_[d] = v_ptr;
                                break;
                            }
                        }
                    }
                }
            }
            body_idx = 1;
        }
        if (body_idx < n.children.size() && n.children[body_idx]) {
            out->children.push_back(lower_stmt(*n.children[body_idx]));
        } else {
            out->children.push_back(make_node(IrKind::Block, n));
        }
        return out;
    }

    IrNodePtr lower_for_init(const Node& n) {
        if (n.kind == NodeKind::VarDecl) return lower_var_decl(n);
        if (n.kind == NodeKind::ExprStmt) return lower_expr_stmt(n);
        // Multi-declarator init `for (int i = 0, j = 10; …; …)` —
        // the for-stmt rule wraps the N VarDecls in a `Block` so
        // ForStmt stays at 4 children. Lower each VarDecl into the
        // emitted IR Block so the locals come into scope. Without
        // this, the init Block lowered to an EMPTY IR Block and the
        // cond / iter NameRefs to `i` / `j` placeholder'd as
        // "ambiguous or unresolved name".
        if (n.kind == NodeKind::Block) {
            auto block = make_node(IrKind::Block, n);
            for (const auto& c : n.children) {
                if (!c) continue;
                if (c->kind == NodeKind::VarDecl) {
                    block->children.push_back(lower_var_decl(*c));
                } else if (c->kind == NodeKind::ExprStmt) {
                    block->children.push_back(lower_expr_stmt(*c));
                }
            }
            return block;
        }
        return make_node(IrKind::Block, n);
    }

    IrNodePtr lower_return(const Node& n) {
        // Bare Return node. Cleanup for every live local on the way
        // out fires automatically: each enclosing Block runs its
        // `cleanup` when this Return's Returned-flow propagates past
        // it. Any temps materialised by the return expression sit in
        // the immediately-enclosing Block's frame and so destruct
        // *after* the Return value has been evaluated — the correct
        // order, since the dtor must observe the temp's constructed
        // state.
        auto out = make_node(IrKind::Return, n);
        if (!n.children.empty() && n.children[0]) {
            // Brace-elided return: `return {a, b};` against a function
            // returning a class type T is aggregate-init of T. The
            // generic InitList lowering can't reach the return type,
            // so route through `lower_class_construct` with the
            // function's class return type when the operand is a
            // multi-element InitList.
            TypePtr ret_t = current_fn_ ? current_fn_->return_type : nullptr;
            const Node& operand = *n.children[0];
            IrNodePtr expr;
            if (operand.kind == NodeKind::InitList
                && operand.children.size() >= 2
                && ret_t && ret_t->kind == TypeKind::Struct
                && ret_t->class_def) {
                expr = lower_class_construct(operand, ret_t->class_def, ret_t);
            } else {
                expr = lower_expr(operand);
            }
            if (ret_t && ret_t->kind == TypeKind::Reference) {
                // Return-by-reference: yield the bound storage as a
                // `Value*`, mirroring how reference parameters are
                // passed. The caller turns it back into a place when
                // the call result is used as an lvalue.
                out->children.push_back(bind_ref(std::move(expr), ret_t, n));
            } else {
                IrNodePtr rv = to_rvalue(std::move(expr));
                rv = promote_integral_if_needed(ret_t, std::move(rv), n);
                out->children.push_back(std::move(rv));
            }
        }
        return out;
    }

    // Build the complete destruction sequence for a class-typed
    // local. The local is the most-derived object of its scope, so
    // after `Call(~T)` we emit one `Call(~V)` per virtual base
    // subobject in reverse construction order. Returns null when
    // the local has no resolvable dtor — implicit-dtor synthesis
    // populates one for every class, so a null here points at a
    // synthesis miss.
    IrNodePtr emit_local_dtor_call(Variable* local, const Node& src) {
        if (!local || !local->type
            || local->type->kind != TypeKind::Struct
            || !local->type->class_def) {
            return nullptr;
        }
        Class* cls = local->type->class_def;
        Function* dtor = find_dtor(cls);
        if (!dtor) return nullptr;
        auto fresh_local_lvalue = [&]() -> IrNodePtr {
            auto var_ref = make_node(IrKind::VarRef, src);
            var_ref->var_ref = local;
            var_ref->type = local->type;
            return var_ref;
        };
        return build_complete_destruction(
            cls, local->type, dtor, fresh_local_lvalue, src);
    }

    IrNodePtr lower_expr_stmt(const Node& n) {
        // `throw expr;` parses as ExprStmt(ThrowExpr(expr)). At
        // statement position we lower directly to IrKind::Throw so
        // the unwinding flows up through the interpreter's host-side
        // try/catch wrappers instead of being treated as a normal
        // expression. ThrowExpr inside a sub-expression (e.g. as a
        // ternary arm) still hits the lower_expr placeholder path —
        // a rare shape, deferred.
        if (n.children.size() == 1 && n.children[0]
            && n.children[0]->kind == NodeKind::ThrowExpr) {
            return lower_throw(*n.children[0]);
        }
        auto out = make_node(IrKind::ExprStmt, n);
        if (!n.children.empty() && n.children[0]) {
            out->children.push_back(lower_expr(*n.children[0]));
        }
        return out;
    }

    IrNodePtr lower_throw(const Node& n) {
        auto out = make_node(IrKind::Throw, n);
        if (!n.children.empty() && n.children[0]) {
            auto operand = to_rvalue(lower_expr(*n.children[0]));
            out->type = operand->type;
            out->children.push_back(std::move(operand));
        }
        return out;
    }

    // Append per-element assignment IR for an array-typed lvalue prefix
    // `lhs_prefix` (e.g. `Subscript(VarRef(v), k)`). When `elem_ast` is
    // itself an `InitList` and `elem_type` is an array, recurse —
    // emits nested `Subscript(Subscript(v, k), j) = e_kj` for 2D / N-D
    // C-array brace-init like `int a[2][3] = {{1,2,3},{4,5,6}};`.
    // Otherwise builds an `Assign(lhs_prefix, lower_expr(elem_ast))`
    // ExprStmt.
    void emit_array_assigns(IrNode& block,
                              const Node& elem_ast,
                              IrNodePtr lhs_prefix,
                              TypePtr elem_type,
                              const Node& src) {
        if (elem_ast.kind == NodeKind::InitList
            && elem_type
            && elem_type->kind == TypeKind::Array) {
            TypePtr inner_type = elem_type->array.elem;
            const std::uint32_t inner_len = elem_type->array.size;
            // Save lhs_prefix's IR layout so we can reproduce it per
            // sub-index. `lhs_prefix` is consumed once; subsequent
            // siblings re-build via the helper.
            auto build_prefix = [&]() -> IrNodePtr {
                // Deep-clone the Subscript/VarRef chain. Tree-IR nodes
                // own their children, so a structural clone is needed.
                std::function<IrNodePtr(const IrNode&)> clone =
                    [&](const IrNode& n) -> IrNodePtr {
                    auto out = make_node(n.kind, src);
                    out->type = n.type;
                    out->var_ref = n.var_ref;
                    out->callee = n.callee;
                    out->class_ref = n.class_ref;
                    out->field_index = n.field_index;
                    out->int_value = n.int_value;
                    out->float_value = n.float_value;
                    out->un_op = n.un_op;
                    out->bin_op = n.bin_op;
                    for (auto& c : n.children) {
                        if (c) out->children.push_back(clone(*c));
                    }
                    return out;
                };
                return clone(*lhs_prefix);
            };
            for (std::size_t j = 0;
                 j < elem_ast.children.size() && j < inner_len; ++j) {
                const Node* sub_ast = elem_ast.children[j].get();
                if (!sub_ast) continue;
                auto subscript = make_node(IrKind::Subscript, src);
                subscript->type = inner_type;
                subscript->children.push_back(build_prefix());
                auto idx = make_node(IrKind::IntConst, src);
                idx->int_value = static_cast<std::int64_t>(j);
                idx->type = module_->types.int_t(32, true);
                subscript->children.push_back(std::move(idx));
                emit_array_assigns(block, *sub_ast,
                                    std::move(subscript), inner_type, src);
            }
            return;
        }
        auto rhs = to_rvalue(lower_expr(elem_ast));
        if (!rhs) return;
        auto assign = make_node(IrKind::Assign, src);
        assign->type = elem_type;
        assign->children.push_back(std::move(lhs_prefix));
        assign->children.push_back(std::move(rhs));
        auto stmt = make_node(IrKind::ExprStmt, src);
        stmt->children.push_back(std::move(assign));
        block.children.push_back(std::move(stmt));
    }

    IrNodePtr lower_var_decl(const Node& n) {
        if (n.children.size() < 2) return placeholder(n, "var-decl missing parts");
        const Node& name_n = *n.children[1];
        if (name_n.kind != NodeKind::NameRef) {
            return placeholder(n, "var-decl name not NameRef");
        }
        auto v = std::make_unique<Variable>();
        v->name = name_n.text;
        v->type = lower_type(*n.children[0]);
        // `int arr[] = {…};` — size-deduced array. `lower_type`
        // returns null for an `ArrayType` without an explicit size
        // child, so we lift the count from the InitList and synthesize
        // an Array type of that size. Without this the local stays
        // typed as `?` and any subscript / element-init lowering bails.
        if (!v->type
            && n.children[0]
            && n.children[0]->kind == NodeKind::ArrayType
            && !n.children[0]->children.empty()
            && n.children.size() >= 3
            && n.children[2]
            && n.children[2]->kind == NodeKind::InitList) {
            TypePtr elem = lower_type(*n.children[0]->children[0]);
            if (elem) {
                v->type = module_->types.array_of(
                    elem,
                    static_cast<std::uint32_t>(
                        n.children[2]->children.size()));
            }
        }
        v->start_loc = n.start_loc;
        v->ast_back = &n;
        Variable* v_ptr = v.get();
        current_fn_->locals.push_back(std::move(v));

        if (current_scope_) {
            const auto* decls = current_scope_->find_direct(name_n.text);
            if (decls) {
                for (Declaration* d : *decls) {
                    if (d->ast_node == &n) {
                        var_map_[d] = v_ptr;
                        break;
                    }
                }
            }
        }

        // Brace-init for class types: `Point p = {7, 13};` (aggregate)
        // or `Point p = {.x = 7};` (designated). Standard says aggregate
        // init: each top-level InitList element initialises the
        // corresponding field. Desugars at the IR level into a Block of
        // (default-init VarDecl, per-field Assigns). Fires even for a
        // single-element InitList (`One x{13}`) — without this the
        // generic init-path lowers `{13}` as a scalar IntConst and the
        // VarDecl stores `13` instead of a struct value.
        if (v_ptr->type
            && v_ptr->type->kind == TypeKind::Struct
            && v_ptr->type->class_def
            && n.children.size() >= 3
            && n.children[2]
            && n.children[2]->kind == NodeKind::InitList) {
            // Empty brace `A a{}` — value-init. If the class has a
            // user-declared default ctor, call it; otherwise leave
            // the default-init VarDecl alone (storage already zeroed
            // via `default_value`).
            if (n.children[2]->children.empty()) {
                if (auto block = build_class_ctor_call_block(
                        n, v_ptr, *n.children[2])) {
                    if (!block_locals_.empty()) {
                        block_locals_.back().push_back(v_ptr);
                    }
                    return block;
                }
                // Fall through to the generic VarDecl emission below.
            }
        }
        if (v_ptr->type
            && v_ptr->type->kind == TypeKind::Struct
            && v_ptr->type->class_def
            && n.children.size() >= 3
            && n.children[2]
            && n.children[2]->kind == NodeKind::InitList
            && !n.children[2]->children.empty()) {
            // `Pair p{Pair{3,4}}` — a single-element InitList whose
            // element is already of the variable's struct type is
            // copy-initialisation, not aggregate init. Without this
            // guard we'd try to assign the Pair element to field 0
            // (an int) and silently produce wrong IR. Probe the
            // element by lowering it: its type is the most reliable
            // signal we have. If it matches the variable's class, fall
            // through to the generic init path so the value flows
            // through `to_rvalue` and copy-constructs `p`.
            bool copy_init_single = false;
            const Node& il = *n.children[2];
            if (il.children.size() == 1 && il.children[0]) {
                IrNodePtr probe = lower_expr(*il.children[0]);
                if (probe && probe->type
                    && probe->type->kind == TypeKind::Struct
                    && probe->type->class_def == v_ptr->type->class_def) {
                    copy_init_single = true;
                }
            }
            if (!copy_init_single) {
                // CB-47: when the variable IS itself
                // `std::initializer_list<E>`, synthesise backing
                // storage and bind the IL view directly. This shape
                // would otherwise tumble through the IL-ctor-call /
                // class-ctor-call / aggregate-init fallbacks (none
                // of which know how to populate the IL's `begin_` /
                // `size_` from a brace list) and end up as a bare
                // VarDecl with default-init storage.
                {
                    const std::string_view cls_name =
                        v_ptr->type->class_def->name;
                    if (cls_name.size() >= 17
                        && cls_name.substr(0, 17) == "initializer_list<") {
                        if (auto block = build_il_var_init_block(
                                n, v_ptr, *n.children[2])) {
                            if (!block_locals_.empty()) {
                                block_locals_.back().push_back(v_ptr);
                            }
                            return block;
                        }
                    }
                }
                // [over.match.list]/1: for brace-init, a ctor taking
                // a single `initializer_list<E>` is preferred over
                // per-element matching. Build the IL value (backing
                // array + struct holding {begin_, size_}) and emit a
                // single-arg ctor call.
                {
                    Class* il_cls = nullptr;
                    if (Function* ctor =
                            pick_il_constructor(v_ptr->type->class_def,
                                                  il_cls)) {
                        if (auto block = build_il_ctor_call_block(
                                n, v_ptr, *n.children[2], ctor, il_cls)) {
                            if (!block_locals_.empty()) {
                                block_locals_.back().push_back(v_ptr);
                            }
                            return block;
                        }
                    }
                }
                // [dcl.init.list]/3.6: aggregate init is only valid
                // when T is an aggregate — and "aggregate" excludes
                // any class with a user-declared / user-provided
                // constructor. So when a matching ctor exists for
                // this arity, prefer the ctor-call path; only fall
                // back to aggregate when no user ctor matches.
                // `A(int p, int q) : x(p*2), y(q+100) {}` followed by
                // `A a{4, 5}` previously did aggregate (assigning
                // 4 / 5 directly into the fields) — silently
                // bypassing the ctor's logic. Now the matching
                // ctor runs and the user gets `x=8, y=105`.
                if (auto block = build_class_ctor_call_block(
                        n, v_ptr, *n.children[2])) {
                    if (!block_locals_.empty()) {
                        block_locals_.back().push_back(v_ptr);
                    }
                    return block;
                }
                if (auto block =
                        build_class_brace_init_block(n, v_ptr, *n.children[2])) {
                    if (!block_locals_.empty()) {
                        block_locals_.back().push_back(v_ptr);
                    }
                    return block;
                }
            }
        }
        // Paren-init for class types: `A a(8, 9);` parses as
        // `VarDecl(A, a, ParenGroup(ArgList(...)))`; `A a(7);`
        // (single arg) folds to `VarDecl(A, a, ParenExpr(IntegerLit
        // 7))` because the unary-paren rule fires before arg-list
        // can wrap. Both shapes need to land on the ctor-call path.
        if (v_ptr->type
            && v_ptr->type->kind == TypeKind::Struct
            && v_ptr->type->class_def
            && n.children.size() >= 3
            && n.children[2]) {
            const Node* init = n.children[2].get();
            // ArgList nested inside ParenGroup — `A a(8, 9)`.
            if (init->kind == NodeKind::ParenGroup
                && !init->children.empty()
                && init->children[0]
                && init->children[0]->kind == NodeKind::ArgList) {
                if (auto block = build_class_ctor_call_block(
                        n, v_ptr, *init->children[0])) {
                    if (!block_locals_.empty()) {
                        block_locals_.back().push_back(v_ptr);
                    }
                    return block;
                }
            } else if (init->kind == NodeKind::ParenExpr
                        && !init->children.empty()
                        && init->children[0]) {
                // Single-arg `A a(7)` folds the inner expression as a
                // `ParenExpr`. The helper expects a node whose
                // children are the call args, so reuse the
                // ParenExpr's children list — its single child IS the
                // sole argument.
                if (auto block = build_class_ctor_call_block(
                        n, v_ptr, *init)) {
                    if (!block_locals_.empty()) {
                        block_locals_.back().push_back(v_ptr);
                    }
                    return block;
                }
            }
        }
        // Multi-element brace-init for arrays: `int v[3] = {1, 2, 3};`,
        // including nested forms like `int v[2][3] = {{1,2,3},{4,5,6}};`
        // and trailing-elision shapes like `int v[3][2] = {{1,2}};`
        // (missing elements zero-init via `default_value`).
        if (v_ptr->type
            && v_ptr->type->kind == TypeKind::Array
            && n.children.size() >= 3
            && n.children[2]
            && n.children[2]->kind == NodeKind::InitList) {
            const Node& init_list = *n.children[2];
            auto block = make_node(IrKind::Block, n);
            // 1. Default-init VarDecl — gives us the array's storage.
            auto vd = make_node(IrKind::VarDecl, n);
            vd->var_ref = v_ptr;
            block->children.push_back(std::move(vd));
            // 2. Per-element Assigns: subscript[i] = init_list[i].
            //    Standard rule [dcl.init.aggr]/4: missing trailing
            //    elements value-initialise — `default_value` already
            //    zero-inits all slots, so we only emit assigns for
            //    elements actually present.
            TypePtr elem_type = v_ptr->type->array.elem;
            // Build a `Subscript(VarRef(v), k)` lvalue prefix for
            // each top-level element. Nested InitList → recursive
            // subscript chain handled by `emit_array_assigns`.
            auto make_var_ref = [&]() {
                auto vr = make_node(IrKind::VarRef, n);
                vr->var_ref = v_ptr;
                vr->type = v_ptr->type;
                return vr;
            };
            for (std::size_t k = 0;
                 k < init_list.children.size()
                  && k < v_ptr->type->array.size;
                 ++k) {
                const Node* elem_ast = init_list.children[k].get();
                if (!elem_ast) continue;
                auto subscript = make_node(IrKind::Subscript, n);
                subscript->type = elem_type;
                subscript->children.push_back(make_var_ref());
                {
                    auto idx_const = make_node(IrKind::IntConst, n);
                    idx_const->int_value = static_cast<std::int64_t>(k);
                    idx_const->type = module_->types.int_t(32, true);
                    subscript->children.push_back(std::move(idx_const));
                }
                emit_array_assigns(*block, *elem_ast,
                                    std::move(subscript), elem_type, n);
            }
            return block;
        }

        auto out = make_node(IrKind::VarDecl, n);
        out->var_ref = v_ptr;
        if (n.children.size() >= 3 && n.children[2]) {
            // `std::initializer_list<T> il = {…}` — we have no
            // backing-storage synthesis at the IR level yet, so a
            // multi-element brace init would land as a placeholder.
            // Emit a bare VarDecl (default-init) instead — the
            // static_assert path reads through `substitute_constexpr_
            // locals` and handles `.size()` / `.begin()` / subscript
            // off the InitList directly, so the runtime slot's value
            // doesn't matter for compile-time checks. Runtime uses
            // would still hit a placeholder if the variable is read,
            // making the limitation visible at the read site.
            const Node& init_ast = *n.children[2];
            // Peel `const` / `volatile` wrapper to find the
            // underlying `TemplateId initializer_list<…>` — `auto`
            // deduction adds a `QualifiedType const` shell, but the
            // backing-storage gap is the same either way.
            const Node* ty_probe = n.children[0].get();
            while (ty_probe
                    && ty_probe->kind == NodeKind::QualifiedType
                    && !ty_probe->children.empty()) {
                ty_probe = ty_probe->children[0].get();
            }
            auto template_head_leaf = [](const Node* tid) -> const Node* {
                // The head of a TemplateId is either a bare NameRef
                // (`initializer_list<E>`) or a QualifiedName whose
                // last component names the template
                // (`std::initializer_list<E>`). Peel to the trailing
                // NameRef.
                if (!tid || tid->kind != NodeKind::TemplateId
                    || tid->children.empty()
                    || !tid->children[0]) return nullptr;
                const Node* head = tid->children[0].get();
                if (head->kind == NodeKind::NameRef) return head;
                if (head->kind == NodeKind::QualifiedName
                    && !head->children.empty()
                    && head->children.back()
                    && head->children.back()->kind == NodeKind::NameRef) {
                    return head->children.back().get();
                }
                return nullptr;
            };
            const Node* il_leaf = template_head_leaf(ty_probe);
            const bool il_var = il_leaf
                && il_leaf->text == "initializer_list"
                && init_ast.kind == NodeKind::InitList
                && init_ast.children.size() >= 1;
            if (il_var
                && v_ptr->type
                && v_ptr->type->kind == TypeKind::Struct
                && v_ptr->type->class_def) {
                if (auto block = build_il_var_init_block(
                        n, v_ptr, init_ast)) {
                    if (!block_locals_.empty()) {
                        block_locals_.back().push_back(v_ptr);
                    }
                    return block;
                }
            }
            if (!il_var) {
                auto init = lower_expr(*n.children[2]);
                // Captureless lambda → function pointer conversion
                // (C++11). When the destination is a `Pointer(Function)`
                // and the source is a closure-class lvalue whose
                // operator() body doesn't depend on `this` (no
                // captures, no `[*this]`), the standard provides an
                // implicit conversion to a static function pointer.
                // The IR-side trick is simple: take the closure's
                // operator() function as a `FuncAddr`. The call site
                // routes through the function-pointer call path,
                // which lower_call_expr emits without a `this` arg —
                // matching what the captureless body expects.
                if (v_ptr->type
                    && v_ptr->type->kind == TypeKind::Pointer
                    && v_ptr->type->pointee
                    && v_ptr->type->pointee->kind == TypeKind::Function
                    && init && init->type
                    && init->type->kind == TypeKind::Struct
                    && init->type->class_def
                    && (init->kind == IrKind::VarRef
                         || init->kind == IrKind::Construct)) {
                    Class* cls = init->type->class_def;
                    if (cls->fields.empty()) {
                        // Captureless — find the operator() method
                        // and emit its address.
                        bool ambig = false;
                        Function* method = find_method(
                            cls, std::string_view("operator()"),
                            ambig, /*receiver_is_const=*/false);
                        if (method) {
                            auto out_addr = make_node(IrKind::FuncAddr, n);
                            out_addr->callee = method;
                            // Build the function-pointer type: same
                            // return / param shape as the method
                            // (minus `this`).
                            std::vector<TypePtr> param_types;
                            for (std::size_t i = 1;
                                 i < method->params.size(); ++i) {
                                if (method->params[i]) {
                                    param_types.push_back(
                                        method->params[i]->type);
                                }
                            }
                            TypePtr fn_t = module_->types.function_of(
                                method->return_type, param_types);
                            out_addr->type =
                                module_->types.pointer_to(fn_t);
                            init = std::move(out_addr);
                        }
                    }
                }
                const bool is_ref = v_ptr->type
                    && v_ptr->type->kind == TypeKind::Reference;
                if (is_ref) {
                    out->children.push_back(
                        bind_ref(std::move(init), v_ptr->type, n));
                } else {
                    IrNodePtr rv = to_rvalue(std::move(init));
                    rv = promote_integral_if_needed(v_ptr->type, std::move(rv), n);
                    out->children.push_back(std::move(rv));
                }
            }
        }
        // Register the local with the current Block so its dtor fires
        // at scope exit. Reference locals don't own their referent and
        // are excluded — the bound object's owner runs its own dtor.
        if (v_ptr->type
            && v_ptr->type->kind == TypeKind::Struct
            && v_ptr->type->class_def
            && !block_locals_.empty()) {
            block_locals_.back().push_back(v_ptr);
        }
        return out;
    }

    // Build the unrolled IR for `T name = { e0, e1, … };` or the
    // designated form `{ .a = …, .b = … }` against a class type:
    //
    //   Block {
    //     VarDecl name (Struct T)             ← default-init
    //     Assign FieldAccess(name, 0) = e0
    //     Assign FieldAccess(name, 1) = e1
    //     …
    //   }
    //
    // For designators, the field index comes from the class's own
    // data members (looked up by name). For positional elements, the
    // index walks the class's own data members in source order.
    // Returns null if anything looks unhandled — caller falls back
    // to the regular var-decl lowering (which emits a placeholder).
    // Pick a constructor of `cls` whose declared params match
    // `arg_count`. Default arguments make `params.size() - defaults`
    // ≤ arg_count ≤ params.size() viable; for V1 we just match exact
    // arity. Returns nullptr when no unique ctor matches.
    Function* pick_constructor(Class* cls, std::size_t arg_count) {
        Function* match = nullptr;
        for (Function* m : cls->methods) {
            if (!m->is_constructor) continue;
            if (m->owning_class != cls) continue;
            // Param count excludes the synth `this` (first param).
            const std::size_t user_params = m->params.size() >= 1
                                              ? m->params.size() - 1
                                              : 0;
            if (user_params != arg_count) continue;
            if (match) return nullptr;  // ambiguous; bail
            match = m;
        }
        return match;
    }

    // Per-arg compatibility score against a ctor's user param at
    // index `param_idx` (skipping the synth `this`). Higher = better.
    // Returns -1 to reject (param's type is known and incompatible).
    int ctor_param_score(const Function& ctor,
                          std::size_t param_idx,
                          const TypePtr& arg_type) {
        if (param_idx + 1 >= ctor.params.size()) return -1;
        const Variable& pv = *ctor.params[param_idx + 1];
        TypePtr pt = pv.type;
        // Peel one level of reference on BOTH sides: `const T&` /
        // `T&&` params bind to a T arg, and an arg coming from a
        // ref-returning expression (`static_cast<T&&>(x)`) carries
        // a `Reference` type slot that we likewise need to peel
        // before comparing.
        if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
        TypePtr at = arg_type;
        if (at && at->kind == TypeKind::Reference) at = at->pointee;
        // The param type didn't lower (carries the class instance's
        // own self-reference, e.g. `const vector&` inside `vector`,
        // where lower_type returns `Reference(nullptr)`). Fall back
        // to AST inspection: read the param-decl's type AST and look
        // for a NameRef matching the arg's class / BuiltinType
        // matching the arg's builtin kind.
        if (!pt && pv.ast_back
            && !pv.ast_back->children.empty()
            && pv.ast_back->children[0]) {
            const Node* pty = pv.ast_back->children[0].get();
            // Peel QualifiedType (const / volatile) + ReferenceType.
            while (pty && (pty->kind == NodeKind::QualifiedType
                           || pty->kind == NodeKind::ReferenceType)) {
                if (pty->children.empty()) break;
                pty = pty->children[0].get();
            }
            if (!pty) return 1;
            if (pty->kind == NodeKind::NameRef && at
                && at->kind == TypeKind::Struct
                && at->class_def) {
                std::string_view cn = at->class_def->name;
                // Same leaf identifier or matching full-instance
                // name prefix (`vector<int, allocator<int>>` vs
                // `vector`). NameRef text is the unsubstituted
                // primary's identifier; compare its prefix.
                if (cn.size() >= pty->text.size()
                    && cn.substr(0, pty->text.size()) == pty->text) {
                    return 90;
                }
                return -1;
            }
            if (pty->kind == NodeKind::BuiltinType && at
                && (at->kind == TypeKind::Int
                    || at->kind == TypeKind::Float
                    || at->kind == TypeKind::Bool)) {
                return 50;
            }
            // Conservative: param-type AST in a shape we don't yet
            // analyze (PointerType, TemplateId, etc.). Accept with
            // low score so unambiguous matches still win.
            return 1;
        }
        if (!pt) return 1;
        if (!at) return 1;
        // Both lowered. Compare structurally.
        if (pt->kind == TypeKind::Struct
            && at->kind == TypeKind::Struct
            && pt->class_def
            && pt->class_def == at->class_def) {
            // Disambiguate copy vs move ctor: cpplet's IR collapses
            // both `T&` and `T&&` to `TypeKind::Reference`, so we
            // peek the param-decl AST's `ReferenceType.punct_id` to
            // tell lvalue-ref (`&` = `Amp`) from rvalue-ref (`&&` =
            // `LogicalAnd`). The arg's value category isn't tracked
            // by the IR either; preferring lvalue-ref param matches
            // the C++ rule for the common lvalue-arg case, and
            // rvalue-arg call sites can still be supported once
            // value-category tracking lands.
            bool is_rvalue_ref = false;
            if (pv.ast_back
                && !pv.ast_back->children.empty()
                && pv.ast_back->children[0]) {
                const Node* pty = pv.ast_back->children[0].get();
                if (pty && pty->kind == NodeKind::ReferenceType
                    && pty->punct_id == PunctuatorId::LogicalAnd) {
                    is_rvalue_ref = true;
                }
            }
            // Detect xvalue / rref-producing arg: the un-peeled
            // arg type is `Reference(Struct)`, signalling a
            // `static_cast<T&&>(...)` or a ref-returning call's
            // result. In that case prefer the move ctor; otherwise
            // (plain Struct lvalue) prefer the copy ctor.
            const bool arg_is_rref = arg_type
                && arg_type->kind == TypeKind::Reference;
            if (is_rvalue_ref) {
                return arg_is_rref ? 110 : 80;
            }
            return arg_is_rref ? 90 : 100;
        }
        if (pt->kind == TypeKind::Struct
            && at->kind != TypeKind::Struct) {
            return -1;
        }
        if (at->kind == TypeKind::Struct
            && pt->kind != TypeKind::Struct) {
            return -1;
        }
        // Both builtin / pointer — trust the builtin conversion path.
        if (pt->kind == at->kind) return 60;
        return 30;
    }

    // Type-aware ctor pick. Filters by arg count then scores each
    // candidate against the supplied arg types; picks the strict
    // best. Falls back to the arity-only variant when arg_types is
    // empty (no type info available at the call site).
    // Count the trailing user-params (i.e. excluding the implicit
    // `this` at slot 0) that carry default-init expressions in the
    // ctor's source AST. CtorDef shape: [NameRef, ParamList, …]; each
    // ParamDecl has 3 children when a default is present, 2
    // otherwise. Returns 0 for synthesised ctors without an
    // accessible AST (defaulted / implicit copy / move) — those
    // require exact arity.
    std::size_t ctor_trailing_defaults(const Function& ctor) {
        if (!ctor.ast_back) return 0;
        const Node& n = *ctor.ast_back;
        if (n.kind != NodeKind::CtorDef && n.kind != NodeKind::CtorDecl) {
            return 0;
        }
        if (n.children.size() < 2 || !n.children[1]) return 0;
        const Node& pl = *n.children[1];
        if (pl.kind != NodeKind::ParamList) return 0;
        // Walk forward; count the longest suffix of consecutive
        // ParamDecls whose children include a default-init child.
        std::size_t trailing = 0;
        for (std::size_t i = 0; i < pl.children.size(); ++i) {
            const Node* pd = pl.children[i].get();
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            const bool has_default = pd->children.size() >= 3
                                      && pd->children[2];
            if (has_default) {
                ++trailing;
            } else {
                trailing = 0;
            }
        }
        return trailing;
    }

    Function* pick_constructor(Class* cls,
                                const std::vector<TypePtr>& arg_types) {
        Function* best = nullptr;
        int best_score = -1;
        bool ambiguous = false;
        for (Function* m : cls->methods) {
            if (!m->is_constructor) continue;
            if (m->owning_class != cls) continue;
            const std::size_t user_params = m->params.size() >= 1
                                              ? m->params.size() - 1
                                              : 0;
            // Accept calls with fewer args than the ctor has if the
            // missing trailing positions all carry default-init
            // expressions in the source. `complex<T>(T r = 0, T i = 0)`
            // invoked as `complex<double>(5.0)` matches via `defaults`
            // filling slot 1. Without this `pick_constructor` rejected
            // the only viable ctor, var-decl lowering fell through to
            // a non-ctor path, and the local was stored as a scalar
            // FloatConst (CB-46).
            if (arg_types.size() > user_params) continue;
            const std::size_t defaults = ctor_trailing_defaults(*m);
            if (user_params - arg_types.size() > defaults) continue;
            int sum = 0;
            bool reject = false;
            for (std::size_t i = 0; i < arg_types.size(); ++i) {
                int s = ctor_param_score(*m, i, arg_types[i]);
                if (s < 0) { reject = true; break; }
                sum += s;
            }
            if (reject) continue;
            // Prefer exact-arity matches over default-padded ones —
            // when both `X(T)` and `X(T, T=0)` exist for a 1-arg call,
            // [over.match] favours the more specialised concrete
            // signature. Cheap tiebreak: bonus for exact arity.
            if (arg_types.size() == user_params) sum += 1;
            if (sum > best_score) {
                best = m;
                best_score = sum;
                ambiguous = false;
            } else if (sum == best_score) {
                ambiguous = true;
            }
        }
        if (ambiguous) return nullptr;
        return best;
    }

    // Emit `Block(VarDecl(default a), ExprStmt(Call(ctor, &a, args)))`
    // when `cls` has a user-declared ctor with matching arity. Returns
    // nullptr when no ctor is found — caller falls through to the
    // existing aggregate / placeholder paths. `args_holder` is the
    // node carrying the call-side argument children (an `InitList` for
    // `A a{4, 5}`, an `ArgList` for `A a(4, 5)`).
    // Pick a constructor whose first non-default param has IR
    // type `Struct(initializer_list<E>)`. Returns the ctor and
    // sets `out_il_cls` to the initializer_list class instance
    // (so callers can find its `begin_` / `size_` fields). Multi-
    // param IL ctors are allowed if the trailing params have
    // default args — `vector(initializer_list<T>, Allocator =
    // Allocator())` fits the common case.
    Function* pick_il_constructor(Class* cls, Class*& out_il_cls) {
        out_il_cls = nullptr;
        Function* match = nullptr;
        for (Function* m : cls->methods) {
            if (!m->is_constructor) continue;
            if (m->owning_class != cls) continue;
            if (m->params.size() < 2) continue;  // [this, il, …]
            Variable* il_param = m->params[1].get();
            if (!il_param || !il_param->type) continue;
            if (il_param->type->kind != TypeKind::Struct) continue;
            Class* il_c = il_param->type->class_def;
            if (!il_c) continue;
            // Match by name prefix — the canonical form is
            // `initializer_list<…>`. Robust against namespace
            // qualification because the IR Class name is stored
            // without leading `std::`.
            const std::string_view nm = il_c->name;
            if (nm.size() < std::size_t{17}) continue;
            if (nm.substr(0, 17) != "initializer_list<") continue;
            if (match) return nullptr;  // ambiguous
            match = m;
            out_il_cls = il_c;
        }
        return match;
    }

    // Find an own-field by name in `cls`'s own field list, skipping
    // inherited base slots.
    bool find_own_field(Class* cls, std::string_view name,
                         std::uint32_t& out_idx, TypePtr& out_type) {
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i < cls->field_origin.size()
                && cls->field_origin[i] != cls) continue;
            if (cls->fields[i].name == name) {
                out_idx = static_cast<std::uint32_t>(i);
                out_type = cls->fields[i].type;
                return true;
            }
        }
        return false;
    }

    // Synthesise `Block(
    //     VarDecl(__il_arr),
    //     for k in 0..N-1: Assign(Subscript(__il_arr, k), elem_k),
    //     VarDecl(__il_obj),
    //     Assign(FieldAccess(__il_obj, begin_), &__il_arr[0]),
    //     Assign(FieldAccess(__il_obj, size_), N),
    //     VarDecl(user),
    //     ExprStmt(Call(ctor, &user, __il_obj)),
    //  )`
    // when the matched ctor takes an `initializer_list<E>` by value
    // and the call site is a brace-init. The user's `v_ptr` Variable
    // ends up holding the ctor's effect on its `this` storage.
    // CB-47: `std::initializer_list<E> il{e0, e1, …};` — synthesise
    // backing storage and bind the user's variable as the IL view.
    //
    //   Block {
    //     E[N] __il_arr;
    //     __il_arr[k] = e_k …
    //     <user> il;                       ← default-init (begin_=0,size_=0)
    //     il.begin_ = &__il_arr[0];
    //     il.size_  = N;
    //   }
    //
    // Returns null if the IL class's expected `begin_` / `size_`
    // fields can't be located (silently falls back to the bare
    // VarDecl path so existing constexpr-only consumers keep
    // working).
    IrNodePtr build_il_var_init_block(const Node& var_decl_ast,
                                       Variable* v_ptr,
                                       const Node& init_list) {
        Class* il_cls = v_ptr->type ? v_ptr->type->class_def : nullptr;
        if (!il_cls) return nullptr;
        std::uint32_t begin_idx = 0;
        TypePtr begin_field_type;
        if (!find_own_field(il_cls, "begin_", begin_idx, begin_field_type)) {
            return nullptr;
        }
        if (!begin_field_type
            || begin_field_type->kind != TypeKind::Pointer
            || !begin_field_type->pointee) return nullptr;
        std::uint32_t size_idx = 0;
        TypePtr size_field_type;
        if (!find_own_field(il_cls, "size_", size_idx, size_field_type)) {
            return nullptr;
        }
        TypePtr elem_type = begin_field_type->pointee;
        const std::uint32_t n_elems =
            static_cast<std::uint32_t>(init_list.children.size());
        TypePtr arr_type = module_->types.array_of(elem_type, n_elems);
        TypePtr il_type = v_ptr->type;

        auto block = make_node(IrKind::Block, var_decl_ast);

        // 1. Hidden backing array, per-element assigns.
        auto arr_var_owned = std::make_unique<Variable>();
        arr_var_owned->name = st_.intern("__il_arr");
        arr_var_owned->type = arr_type;
        arr_var_owned->start_loc = var_decl_ast.start_loc;
        Variable* arr_var = arr_var_owned.get();
        current_fn_->locals.push_back(std::move(arr_var_owned));
        {
            auto vd = make_node(IrKind::VarDecl, var_decl_ast);
            vd->var_ref = arr_var;
            block->children.push_back(std::move(vd));
        }
        for (std::uint32_t k = 0; k < n_elems; ++k) {
            const Node* elem_ast = init_list.children[k].get();
            if (!elem_ast) continue;
            auto rhs = to_rvalue(lower_expr(*elem_ast));
            if (!rhs) return nullptr;
            auto subs = make_node(IrKind::Subscript, var_decl_ast);
            subs->type = elem_type;
            {
                auto vr = make_node(IrKind::VarRef, var_decl_ast);
                vr->var_ref = arr_var;
                vr->type = arr_type;
                subs->children.push_back(std::move(vr));
            }
            {
                auto idx = make_node(IrKind::IntConst, var_decl_ast);
                idx->int_value = static_cast<std::int64_t>(k);
                idx->type = module_->types.int_t(32, true);
                subs->children.push_back(std::move(idx));
            }
            auto assign = make_node(IrKind::Assign, var_decl_ast);
            assign->type = elem_type;
            assign->children.push_back(std::move(subs));
            assign->children.push_back(std::move(rhs));
            auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
            stmt->children.push_back(std::move(assign));
            block->children.push_back(std::move(stmt));
        }

        // 2. User var — default-init (yields a zero-init IL slot).
        {
            auto vd = make_node(IrKind::VarDecl, var_decl_ast);
            vd->var_ref = v_ptr;
            block->children.push_back(std::move(vd));
        }

        // 3. il.begin_ = &__il_arr[0]
        {
            auto vr = make_node(IrKind::VarRef, var_decl_ast);
            vr->var_ref = arr_var;
            vr->type = arr_type;
            auto idx0 = make_node(IrKind::IntConst, var_decl_ast);
            idx0->int_value = 0;
            idx0->type = module_->types.int_t(32, true);
            auto subs = make_node(IrKind::Subscript, var_decl_ast);
            subs->type = elem_type;
            subs->children.push_back(std::move(vr));
            subs->children.push_back(std::move(idx0));
            auto addr = make_node(IrKind::UnaryOp, var_decl_ast);
            addr->un_op = UnOp::AddrOf;
            addr->type = module_->types.pointer_to(elem_type);
            addr->children.push_back(std::move(subs));
            auto user_vr = make_node(IrKind::VarRef, var_decl_ast);
            user_vr->var_ref = v_ptr;
            user_vr->type = il_type;
            auto fa = make_node(IrKind::FieldAccess, var_decl_ast);
            fa->class_ref = il_cls;
            fa->field_index = begin_idx;
            fa->type = begin_field_type;
            fa->children.push_back(std::move(user_vr));
            auto assign = make_node(IrKind::Assign, var_decl_ast);
            assign->type = begin_field_type;
            assign->children.push_back(std::move(fa));
            assign->children.push_back(std::move(addr));
            auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
            stmt->children.push_back(std::move(assign));
            block->children.push_back(std::move(stmt));
        }

        // 4. il.size_ = N
        {
            auto user_vr = make_node(IrKind::VarRef, var_decl_ast);
            user_vr->var_ref = v_ptr;
            user_vr->type = il_type;
            auto fa = make_node(IrKind::FieldAccess, var_decl_ast);
            fa->class_ref = il_cls;
            fa->field_index = size_idx;
            fa->type = size_field_type;
            fa->children.push_back(std::move(user_vr));
            auto n_const = make_node(IrKind::IntConst, var_decl_ast);
            n_const->int_value = static_cast<std::int64_t>(n_elems);
            n_const->type = size_field_type;
            auto assign = make_node(IrKind::Assign, var_decl_ast);
            assign->type = size_field_type;
            assign->children.push_back(std::move(fa));
            assign->children.push_back(std::move(n_const));
            auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
            stmt->children.push_back(std::move(assign));
            block->children.push_back(std::move(stmt));
        }
        return block;
    }

    // CB-47 call-site form. The arg is a brace-init `{e0, e1, ...}`
    // and the callee param's type is `initializer_list<E>`. We
    // synthesise a hidden IL local + backing array in the current
    // function's locals, run the setup as part of an ExprBlock, and
    // yield the IL local's lvalue as the trailing expression so the
    // surrounding call-arg site (rvalue OR reference bind) sees a
    // legitimate IL identity. Mirrors `build_il_var_init_block`
    // structurally but the user-visible IL variable is replaced by
    // a synthetic one.
    IrNodePtr build_il_call_arg_block(const Node& init_list,
                                        TypePtr il_type) {
        if (!il_type || !il_type->class_def) return nullptr;
        Class* il_cls = il_type->class_def;
        std::uint32_t begin_idx = 0;
        TypePtr begin_field_type;
        if (!find_own_field(il_cls, "begin_", begin_idx, begin_field_type)) {
            return nullptr;
        }
        if (!begin_field_type
            || begin_field_type->kind != TypeKind::Pointer
            || !begin_field_type->pointee) return nullptr;
        std::uint32_t size_idx = 0;
        TypePtr size_field_type;
        if (!find_own_field(il_cls, "size_", size_idx, size_field_type)) {
            return nullptr;
        }
        TypePtr elem_type = begin_field_type->pointee;
        const std::uint32_t n_elems =
            static_cast<std::uint32_t>(init_list.children.size());
        TypePtr arr_type = module_->types.array_of(elem_type, n_elems);

        // Synthesise hidden IL temp variable.
        auto il_var_owned = std::make_unique<Variable>();
        il_var_owned->name = st_.intern("__il_tmp");
        il_var_owned->type = il_type;
        il_var_owned->start_loc = init_list.start_loc;
        Variable* il_var = il_var_owned.get();
        current_fn_->locals.push_back(std::move(il_var_owned));

        // n_elems == 0 case: no backing array — IL stays
        // default-initialised (begin_=nullptr, size_=0).
        auto eb = make_node(IrKind::ExprBlock, init_list);

        Variable* arr_var = nullptr;
        if (n_elems > 0) {
            auto arr_var_owned = std::make_unique<Variable>();
            arr_var_owned->name = st_.intern("__il_arg_arr");
            arr_var_owned->type = arr_type;
            arr_var_owned->start_loc = init_list.start_loc;
            arr_var = arr_var_owned.get();
            current_fn_->locals.push_back(std::move(arr_var_owned));
            auto vd = make_node(IrKind::VarDecl, init_list);
            vd->var_ref = arr_var;
            eb->children.push_back(std::move(vd));
            for (std::uint32_t k = 0; k < n_elems; ++k) {
                const Node* elem_ast = init_list.children[k].get();
                if (!elem_ast) continue;
                auto rhs = to_rvalue(lower_expr(*elem_ast));
                if (!rhs) return nullptr;
                auto subs = make_node(IrKind::Subscript, init_list);
                subs->type = elem_type;
                auto vr = make_node(IrKind::VarRef, init_list);
                vr->var_ref = arr_var;
                vr->type = arr_type;
                subs->children.push_back(std::move(vr));
                auto idx = make_node(IrKind::IntConst, init_list);
                idx->int_value = static_cast<std::int64_t>(k);
                idx->type = module_->types.int_t(32, true);
                subs->children.push_back(std::move(idx));
                auto assign = make_node(IrKind::Assign, init_list);
                assign->type = elem_type;
                assign->children.push_back(std::move(subs));
                assign->children.push_back(std::move(rhs));
                auto stmt = make_node(IrKind::ExprStmt, init_list);
                stmt->children.push_back(std::move(assign));
                eb->children.push_back(std::move(stmt));
            }
        }

        // IL local — default-init then field-fill.
        {
            auto vd = make_node(IrKind::VarDecl, init_list);
            vd->var_ref = il_var;
            eb->children.push_back(std::move(vd));
        }
        if (n_elems > 0) {
            // il.begin_ = &__il_arg_arr[0]
            auto vr = make_node(IrKind::VarRef, init_list);
            vr->var_ref = arr_var;
            vr->type = arr_type;
            auto idx0 = make_node(IrKind::IntConst, init_list);
            idx0->int_value = 0;
            idx0->type = module_->types.int_t(32, true);
            auto subs = make_node(IrKind::Subscript, init_list);
            subs->type = elem_type;
            subs->children.push_back(std::move(vr));
            subs->children.push_back(std::move(idx0));
            auto addr = make_node(IrKind::UnaryOp, init_list);
            addr->un_op = UnOp::AddrOf;
            addr->type = module_->types.pointer_to(elem_type);
            addr->children.push_back(std::move(subs));
            auto il_vr = make_node(IrKind::VarRef, init_list);
            il_vr->var_ref = il_var;
            il_vr->type = il_type;
            auto fa = make_node(IrKind::FieldAccess, init_list);
            fa->class_ref = il_cls;
            fa->field_index = begin_idx;
            fa->type = begin_field_type;
            fa->children.push_back(std::move(il_vr));
            auto assign = make_node(IrKind::Assign, init_list);
            assign->type = begin_field_type;
            assign->children.push_back(std::move(fa));
            assign->children.push_back(std::move(addr));
            auto stmt = make_node(IrKind::ExprStmt, init_list);
            stmt->children.push_back(std::move(assign));
            eb->children.push_back(std::move(stmt));
        }
        // il.size_ = N — emit even for N == 0 so the slot is
        // explicit; default-init would also zero it but the field-
        // fill keeps the IR self-describing.
        {
            auto il_vr = make_node(IrKind::VarRef, init_list);
            il_vr->var_ref = il_var;
            il_vr->type = il_type;
            auto fa = make_node(IrKind::FieldAccess, init_list);
            fa->class_ref = il_cls;
            fa->field_index = size_idx;
            fa->type = size_field_type;
            fa->children.push_back(std::move(il_vr));
            auto n_const = make_node(IrKind::IntConst, init_list);
            n_const->int_value = static_cast<std::int64_t>(n_elems);
            n_const->type = size_field_type;
            auto assign = make_node(IrKind::Assign, init_list);
            assign->type = size_field_type;
            assign->children.push_back(std::move(fa));
            assign->children.push_back(std::move(n_const));
            auto stmt = make_node(IrKind::ExprStmt, init_list);
            stmt->children.push_back(std::move(assign));
            eb->children.push_back(std::move(stmt));
        }

        // Trailing expression: the IL local's lvalue.
        auto out_vr = make_node(IrKind::VarRef, init_list);
        out_vr->var_ref = il_var;
        out_vr->type = il_type;
        eb->children.push_back(std::move(out_vr));
        eb->type = il_type;
        return eb;
    }

    IrNodePtr build_il_ctor_call_block(const Node& var_decl_ast,
                                         Variable* v_ptr,
                                         const Node& init_list,
                                         Function* ctor,
                                         Class* il_cls) {
        if (!ctor || !il_cls) return nullptr;
        // The IL class's `begin_` field's pointee type is the element
        // type E. Recover it from the field's IR type.
        std::uint32_t begin_idx = 0;
        TypePtr begin_field_type;
        if (!find_own_field(il_cls, "begin_", begin_idx, begin_field_type)) {
            return nullptr;
        }
        if (!begin_field_type
            || begin_field_type->kind != TypeKind::Pointer
            || !begin_field_type->pointee) return nullptr;
        std::uint32_t size_idx = 0;
        TypePtr size_field_type;
        if (!find_own_field(il_cls, "size_", size_idx, size_field_type)) {
            return nullptr;
        }
        TypePtr elem_type = begin_field_type->pointee;
        const std::uint32_t n_elems =
            static_cast<std::uint32_t>(init_list.children.size());
        TypePtr arr_type = module_->types.array_of(elem_type, n_elems);
        TypePtr il_type = module_->types.struct_of(il_cls);

        auto block = make_node(IrKind::Block, var_decl_ast);

        // 1. Hidden array local.
        auto arr_var_owned = std::make_unique<Variable>();
        arr_var_owned->name = st_.intern("__il_arr");
        arr_var_owned->type = arr_type;
        arr_var_owned->start_loc = var_decl_ast.start_loc;
        Variable* arr_var = arr_var_owned.get();
        current_fn_->locals.push_back(std::move(arr_var_owned));
        {
            auto vd = make_node(IrKind::VarDecl, var_decl_ast);
            vd->var_ref = arr_var;
            block->children.push_back(std::move(vd));
        }

        // 2. Per-element subscript Assigns.
        for (std::uint32_t k = 0; k < n_elems; ++k) {
            const Node* elem_ast = init_list.children[k].get();
            if (!elem_ast) continue;
            auto rhs = to_rvalue(lower_expr(*elem_ast));
            if (!rhs) return nullptr;
            auto subs = make_node(IrKind::Subscript, var_decl_ast);
            subs->type = elem_type;
            {
                auto vr = make_node(IrKind::VarRef, var_decl_ast);
                vr->var_ref = arr_var;
                vr->type = arr_type;
                subs->children.push_back(std::move(vr));
            }
            {
                auto idx = make_node(IrKind::IntConst, var_decl_ast);
                idx->int_value = static_cast<std::int64_t>(k);
                idx->type = module_->types.int_t(32, true);
                subs->children.push_back(std::move(idx));
            }
            auto assign = make_node(IrKind::Assign, var_decl_ast);
            assign->type = elem_type;
            assign->children.push_back(std::move(subs));
            assign->children.push_back(std::move(rhs));
            auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
            stmt->children.push_back(std::move(assign));
            block->children.push_back(std::move(stmt));
        }

        // 3. Hidden IL local.
        auto il_var_owned = std::make_unique<Variable>();
        il_var_owned->name = st_.intern("__il_obj");
        il_var_owned->type = il_type;
        il_var_owned->start_loc = var_decl_ast.start_loc;
        Variable* il_var = il_var_owned.get();
        current_fn_->locals.push_back(std::move(il_var_owned));
        {
            auto vd = make_node(IrKind::VarDecl, var_decl_ast);
            vd->var_ref = il_var;
            block->children.push_back(std::move(vd));
        }

        // 4. Assign `__il_obj.begin_ = &__il_arr[0]`.
        {
            auto vr = make_node(IrKind::VarRef, var_decl_ast);
            vr->var_ref = arr_var;
            vr->type = arr_type;
            auto idx0 = make_node(IrKind::IntConst, var_decl_ast);
            idx0->int_value = 0;
            idx0->type = module_->types.int_t(32, true);
            auto subs = make_node(IrKind::Subscript, var_decl_ast);
            subs->type = elem_type;
            subs->children.push_back(std::move(vr));
            subs->children.push_back(std::move(idx0));
            auto addr = make_node(IrKind::UnaryOp, var_decl_ast);
            addr->un_op = UnOp::AddrOf;
            addr->type = module_->types.pointer_to(elem_type);
            addr->children.push_back(std::move(subs));
            auto il_vr = make_node(IrKind::VarRef, var_decl_ast);
            il_vr->var_ref = il_var;
            il_vr->type = il_type;
            auto fa = make_node(IrKind::FieldAccess, var_decl_ast);
            fa->class_ref = il_cls;
            fa->field_index = begin_idx;
            fa->type = begin_field_type;
            fa->children.push_back(std::move(il_vr));
            auto assign = make_node(IrKind::Assign, var_decl_ast);
            assign->type = begin_field_type;
            assign->children.push_back(std::move(fa));
            assign->children.push_back(std::move(addr));
            auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
            stmt->children.push_back(std::move(assign));
            block->children.push_back(std::move(stmt));
        }

        // 5. Assign `__il_obj.size_ = N`.
        {
            auto il_vr = make_node(IrKind::VarRef, var_decl_ast);
            il_vr->var_ref = il_var;
            il_vr->type = il_type;
            auto fa = make_node(IrKind::FieldAccess, var_decl_ast);
            fa->class_ref = il_cls;
            fa->field_index = size_idx;
            fa->type = size_field_type;
            fa->children.push_back(std::move(il_vr));
            auto n_const = make_node(IrKind::IntConst, var_decl_ast);
            n_const->int_value = static_cast<std::int64_t>(n_elems);
            n_const->type = size_field_type;
            auto assign = make_node(IrKind::Assign, var_decl_ast);
            assign->type = size_field_type;
            assign->children.push_back(std::move(fa));
            assign->children.push_back(std::move(n_const));
            auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
            stmt->children.push_back(std::move(assign));
            block->children.push_back(std::move(stmt));
        }

        // 6. User var default init.
        {
            auto vd = make_node(IrKind::VarDecl, var_decl_ast);
            vd->var_ref = v_ptr;
            block->children.push_back(std::move(vd));
        }

        // 7. `Call(ctor, &user, __il_obj, <defaults>...)`.
        {
            auto user_vr = make_node(IrKind::VarRef, var_decl_ast);
            user_vr->var_ref = v_ptr;
            user_vr->type = v_ptr->type;
            auto this_addr = make_node(IrKind::UnaryOp, var_decl_ast);
            this_addr->un_op = UnOp::AddrOf;
            this_addr->type = module_->types.pointer_to(v_ptr->type);
            this_addr->children.push_back(std::move(user_vr));
            auto il_vr = make_node(IrKind::VarRef, var_decl_ast);
            il_vr->var_ref = il_var;
            il_vr->type = il_type;
            auto call = make_node(IrKind::Call, var_decl_ast);
            call->callee = ctor;
            call->type = ctor->return_type;
            call->children.push_back(std::move(this_addr));
            call->children.push_back(to_rvalue(std::move(il_vr)));
            // Trailing default args: the ctor's params after `this`
            // and `il` may have default initializers (`vector(IL<T>,
            // const Allocator& a = Allocator())`). pick_il_constructor
            // accepted the candidate on shape alone — we need to
            // materialise each default here, otherwise the callee
            // body reads from an unbound param slot. Mirrors the
            // general-call default-fill path further down in this
            // file.
            if (ctor->ast_back
                && ctor->ast_back->children.size() >= 2) {
                // ParamList slot differs by node shape:
                //   FuncDef/FuncDecl: children = (Type, Name, ParamList, …)
                //   CtorDef/CtorDecl: children = (Name, ParamList, …)
                std::size_t pl_idx = SIZE_MAX;
                if (ctor->ast_back->kind == NodeKind::FuncDef
                    || ctor->ast_back->kind == NodeKind::FuncDecl) {
                    pl_idx = 2;
                } else if (ctor->ast_back->kind == NodeKind::CtorDef
                           || ctor->ast_back->kind == NodeKind::CtorDecl) {
                    pl_idx = 1;
                }
                const Node* pl_p = (pl_idx < ctor->ast_back->children.size())
                                      ? ctor->ast_back->children[pl_idx].get()
                                      : nullptr;
                if (pl_p && pl_p->kind == NodeKind::ParamList) {
                    const Node& pl = *pl_p;
                    std::vector<const Node*> param_decls;
                    for (const auto& c : pl.children) {
                        if (c && c->kind == NodeKind::ParamDecl) {
                            param_decls.push_back(c.get());
                        }
                    }
                    // The implicit `this` slot lives at
                    // `ctor->params[0]`; user-visible params start
                    // at index 1 in the IR but index 0 in the AST
                    // ParamList. We've supplied the IL arg (AST idx
                    // 0) above; fill from AST idx 1 onward.
                    for (std::size_t k = 1; k < param_decls.size(); ++k) {
                        const Node* pd = param_decls[k];
                        if (!pd || pd->children.size() < 3 || !pd->children[2]) break;
                        const Node& init_ast = *pd->children[2];
                        const std::size_t pidx = k + 1;  // +1 for `this`
                        TypePtr ref_type = nullptr;
                        if (pidx < ctor->params.size()) {
                            const Variable* p = ctor->params[pidx].get();
                            if (p && p->type
                                && p->type->kind == TypeKind::Reference) {
                                ref_type = p->type;
                            }
                        }
                        auto lowered = lower_expr(init_ast);
                        if (!lowered) break;
                        if (ref_type) {
                            call->children.push_back(
                                bind_ref(std::move(lowered), ref_type, init_ast));
                        } else {
                            call->children.push_back(to_rvalue(std::move(lowered)));
                        }
                    }
                }
            }
            auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
            stmt->children.push_back(std::move(call));
            block->children.push_back(std::move(stmt));
        }
        return block;
    }

    // Member-template ctor instantiation fallback. Walks the class
    // body for `template<class U…> Cls(…params…)` ctors, deduces the
    // template args from the call's arg expressions, and triggers
    // `instantiate_on_demand`. Returns the resulting concrete ctor
    // Function on success, nullptr when no match. CB-72.
    Function* try_instantiate_ctor_template(Class* cls,
                                              const Node& args_holder,
                                              const Node& loc_src) {
        if (!cls || !cls->ast_back) return nullptr;
        const Node& cd = *cls->ast_back;
        const Node* class_body = nullptr;
        for (const auto& c : cd.children) {
            if (c && c->kind == NodeKind::ClassBody) {
                class_body = c.get(); break;
            }
        }
        if (!class_body) return nullptr;
        // Synthesise an ArgList from args_holder's children — the
        // deduction API wants an ArgList-shaped Node.
        Node synth_args;
        synth_args.kind = NodeKind::ArgList;
        synth_args.start_loc = loc_src.start_loc;
        synth_args.end_loc = loc_src.end_loc;
        // Borrow the child nodes by shallow-copying their pointers
        // back through the holder. The ArgList here is only read by
        // deduction; we need ParamDecl-position type inference to
        // see each arg, which uses `infer_type(*c)`. Source AST
        // nodes are stable, so a borrowed deep_copy is fine.
        for (const auto& c : args_holder.children) {
            if (c) synth_args.children.push_back(deep_copy(*c));
        }
        // Locate the outer class Declaration via the class scope's
        // `owning_decl` — this is what `instantiate_on_demand`'s
        // outer_class_inst parameter wants so the substituted ctor
        // body sees the class-template's substituted params.
        const Declaration* outer_inst = nullptr;
        if (Scope* class_scope = st_.scope_for(cls->ast_back)) {
            outer_inst = class_scope->owning_decl;
        }
        Scope* enclosing_scope = current_scope_
            ? current_scope_ : &st_.root();
        for (const auto& member : class_body->children) {
            if (!member || member->kind != NodeKind::TemplateDecl) continue;
            // The wrapped ctor may sit one layer deeper inside a
            // `DeclModifierList` when the ctor carries modifiers
            // (`constexpr Cls(...)` / `explicit Cls(...)`): the
            // parser splices the modifier list above the CtorDef.
            // Peel it so the same lookup works for the
            // `reference_wrapper` shape (CB-72). Restricted to
            // single-user-param ctors (matched against the call
            // arg count) — when multiple template ctors share the
            // same arity (`span<T>(It, size_type)` vs
            // `span<T>(It, End)`), our picker iterates in body
            // order and returns the first that deduces, which can
            // land on the wrong overload because we don't score
            // type compatibility for non-deduced (concrete)
            // params. The CB-72 shape is always 1-arg, so the
            // gate is sufficient.
            const Node* wrapped = nullptr;
            const std::size_t call_arity = synth_args.children.size();
            auto inner_arity = [](const Node* ctor) -> std::size_t {
                if (!ctor || ctor->children.size() < 2) return 0;
                const Node* pl = ctor->children[1].get();
                if (!pl || pl->kind != NodeKind::ParamList) return 0;
                std::size_t n = 0;
                for (const auto& c : pl->children) {
                    if (c && c->kind == NodeKind::ParamDecl) ++n;
                }
                return n;
            };
            for (const auto& tc : member->children) {
                if (!tc) continue;
                if (tc->kind == NodeKind::CtorDef
                    || tc->kind == NodeKind::CtorDecl) {
                    wrapped = tc.get(); break;
                }
                if (tc->kind == NodeKind::DeclModifierList) {
                    for (const auto& mc : tc->children) {
                        if (mc && (mc->kind == NodeKind::CtorDef
                                    || mc->kind == NodeKind::CtorDecl)) {
                            if (call_arity == 1
                                && inner_arity(mc.get()) == 1) {
                                wrapped = mc.get();
                            }
                            break;
                        }
                    }
                    if (wrapped) break;
                }
            }
            if (!wrapped) continue;
            // Make sure NameRef uses of the inner ctor template's
            // params inside the wrapped body carry `is_dependent`
            // — the global mark_dependent_names pass that ran
            // earlier in the pipeline doesn't reliably mark inner-
            // template uses for class-member ctor templates.
            // Without this, `substitute` skips the U→deduced
            // replacement and the IR ends up with a Reference(?)
            // parameter type. CB-72.
            mark_dependent_names(st_, const_cast<Node&>(*member));
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> owned_storage;
            if (!deduce_template_args(*member, synth_args, st_,
                                       enclosing_scope, mapping,
                                       pack_mapping, owned_storage)) {
                continue;
            }
            Declaration* inst_decl = outer_inst
                ? instantiate_on_demand(*member, mapping, pack_mapping,
                                         outer_inst, st_, reg_, diag_)
                : instantiate_on_demand(*member, mapping, pack_mapping,
                                         st_, reg_, diag_);
            if (!inst_decl || !inst_decl->ast_node) continue;
            // The instance Function may not yet be in `fn_ast_to_ir_`
            // because the IR-collection pass ran before this on-
            // demand instantiation. Register it now as a method of
            // `cls`.
            auto it = fn_ast_to_ir_.find(inst_decl->ast_node);
            if (it == fn_ast_to_ir_.end()) {
                const Node& inst_ast = *inst_decl->ast_node;
                if (inst_ast.kind == NodeKind::CtorDef
                    || inst_ast.kind == NodeKind::CtorDecl) {
                    collect_one_constructor(inst_ast, cls, {});
                } else {
                    collect_one_function(inst_ast, cls, {});
                }
                it = fn_ast_to_ir_.find(inst_decl->ast_node);
            }
            if (it != fn_ast_to_ir_.end() && it->second
                && it->second->is_constructor
                && it->second->owning_class == cls) {
                return it->second;
            }
        }
        return nullptr;
    }

    IrNodePtr build_class_ctor_call_block(const Node& var_decl_ast,
                                           Variable* v_ptr,
                                           const Node& args_holder) {
        Class* cls = v_ptr->type ? v_ptr->type->class_def : nullptr;
        if (!cls) return nullptr;
        // Filter out designated-init shapes — those still want
        // aggregate semantics ([dcl.init.aggr]/3).
        for (const auto& c : args_holder.children) {
            if (c && c->kind == NodeKind::DesignatedInit) return nullptr;
        }
        // Lower args once up-front (un-decayed) so we can both type-
        // rank the candidate ctors and reuse the IR nodes for the
        // call. Bail on null lowerings to mirror the previous
        // arg-eval guard.
        std::vector<IrNodePtr> arg_irs;
        std::vector<TypePtr>   arg_types;
        for (const auto& c : args_holder.children) {
            if (!c) continue;
            IrNodePtr ir = lower_expr(*c);
            if (!ir) return nullptr;
            arg_types.push_back(ir->type);
            arg_irs.push_back(std::move(ir));
        }
        // Type-aware picker: filters by arity AND scores each
        // candidate's param types against the lowered arg types,
        // so `H b(a)` with `H(int)` + `H(const H&)` ctors picks the
        // copy ctor (the only one whose first param matches `H`)
        // rather than bailing on "two same-arity matches".
        Function* ctor = pick_constructor(cls, arg_types);
        // Member-template ctor fallback: when no concrete ctor
        // matches, walk the class's AST for `template<…> Cls(…)`
        // ctors, deduce template args from the arg expressions,
        // and instantiate via `instantiate_on_demand`. The
        // resulting concrete ctor lands in `fn_ast_to_ir_` after
        // the IR collection step that runs over the freshly-
        // materialised instance tree. CB-72 — `reference_wrapper`
        // shape `template<class U> refwrap(U&& u)`.
        if (!ctor && cls->ast_back) {
            ctor = try_instantiate_ctor_template(
                cls, args_holder, var_decl_ast);
        }
        if (!ctor) return nullptr;
        auto block = make_node(IrKind::Block, var_decl_ast);
        // 1) Bare default-init VarDecl.
        auto vd = make_node(IrKind::VarDecl, var_decl_ast);
        vd->var_ref = v_ptr;
        block->children.push_back(std::move(vd));
        // 2) Call(ctor, &a, args...). Per-arg: bind_ref when the
        //    corresponding param's IR type is Reference (copy / move
        //    ctor param), else to_rvalue. Mirrors `lower_call_args`.
        auto var_ref = make_node(IrKind::VarRef, var_decl_ast);
        var_ref->var_ref = v_ptr;
        var_ref->type = v_ptr->type;
        auto this_addr = make_node(IrKind::UnaryOp, var_decl_ast);
        this_addr->un_op = UnOp::AddrOf;
        this_addr->type = module_->types.pointer_to(v_ptr->type);
        this_addr->children.push_back(std::move(var_ref));
        auto call = make_node(IrKind::Call, var_decl_ast);
        call->callee = ctor;
        call->type = ctor->return_type;
        call->children.push_back(std::move(this_addr));
        for (std::size_t i = 0; i < arg_irs.size(); ++i) {
            TypePtr ref_type = nullptr;
            const std::size_t pidx = i + 1;  // +1 for synth `this`
            if (pidx < ctor->params.size()) {
                const Variable* p = ctor->params[pidx].get();
                if (p && p->type
                    && p->type->kind == TypeKind::Reference) {
                    ref_type = p->type;
                }
            }
            if (ref_type) {
                call->children.push_back(
                    bind_ref(std::move(arg_irs[i]), ref_type,
                              var_decl_ast));
            } else {
                call->children.push_back(to_rvalue(std::move(arg_irs[i])));
            }
        }
        // Fill in trailing default arguments — `pick_constructor`
        // accepts a ctor with more params than supplied args when the
        // trailing params carry default-init expressions. Lower each
        // missing param's default from the ctor's AST. CB-46:
        // `complex<T>(T r = 0, T i = 0)` called as `complex<double>(5.0)`
        // — without this `im_` defaulted to zero-init of the struct
        // (which happened to be 0) rather than the explicit `= 0`
        // initialiser, and any non-zero default (`T i = 77`) would
        // silently bind 0.
        const std::size_t user_params = ctor->params.size() >= 1
                                          ? ctor->params.size() - 1
                                          : 0;
        if (arg_irs.size() < user_params && ctor->ast_back
            && (ctor->ast_back->kind == NodeKind::CtorDef
                || ctor->ast_back->kind == NodeKind::CtorDecl)
            && ctor->ast_back->children.size() >= 2
            && ctor->ast_back->children[1]) {
            const Node& pl = *ctor->ast_back->children[1];
            if (pl.kind == NodeKind::ParamList) {
                std::vector<const Node*> param_decls;
                for (const auto& c : pl.children) {
                    if (c && c->kind == NodeKind::ParamDecl) {
                        param_decls.push_back(c.get());
                    }
                }
                for (std::size_t k = arg_irs.size();
                     k < param_decls.size(); ++k) {
                    const Node* pd = param_decls[k];
                    if (!pd || pd->children.size() < 3 || !pd->children[2]) {
                        break;
                    }
                    const Node& init_ast = *pd->children[2];
                    auto lowered = lower_expr(init_ast);
                    if (!lowered) break;
                    TypePtr ref_type = nullptr;
                    const std::size_t pidx = k + 1;
                    if (pidx < ctor->params.size()) {
                        const Variable* p = ctor->params[pidx].get();
                        if (p && p->type
                            && p->type->kind == TypeKind::Reference) {
                            ref_type = p->type;
                        }
                    }
                    if (ref_type) {
                        call->children.push_back(
                            bind_ref(std::move(lowered), ref_type,
                                      init_ast));
                    } else {
                        call->children.push_back(to_rvalue(std::move(lowered)));
                    }
                }
            }
        }
        auto stmt = make_node(IrKind::ExprStmt, var_decl_ast);
        stmt->children.push_back(std::move(call));
        block->children.push_back(std::move(stmt));
        return block;
    }

    IrNodePtr build_class_brace_init_block(const Node& var_decl_ast,
                                             Variable* v_ptr,
                                             const Node& init_list) {
        Class* cls = v_ptr->type ? v_ptr->type->class_def : nullptr;
        if (!cls) return nullptr;

        // Compute the local's own-field index → field type map by
        // walking `cls->fields` and skipping vbase / base-subobject
        // slots. cpplet stores virtual bases first, then non-virtual
        // base subobjects, then own data members; the
        // `field_origin` parallel-vector says which class
        // contributes each slot.
        auto own_field_index = [&](std::string_view name,
                                    std::size_t& out_index,
                                    TypePtr& out_type) -> bool {
            for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                if (i < cls->field_origin.size()
                    && cls->field_origin[i] != cls) continue;
                if (cls->fields[i].name == name) {
                    out_index = i;
                    out_type = cls->fields[i].type;
                    return true;
                }
            }
            return false;
        };
        auto positional_field_at = [&](std::size_t pos,
                                        std::size_t& out_index,
                                        TypePtr& out_type) -> bool {
            std::size_t cur = 0;
            for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                if (i < cls->field_origin.size()
                    && cls->field_origin[i] != cls) continue;
                if (cur == pos) {
                    out_index = i;
                    out_type = cls->fields[i].type;
                    return true;
                }
                ++cur;
            }
            return false;
        };

        // Count own (non-base) fields up-front so we can detect the
        // brace-elision shape: a class with exactly one own data
        // member that itself is an aggregate (array / nested struct)
        // accepts `{e0, e1, e2, …}` as shorthand for `{ {e0, e1, e2,
        // …} }` ([dcl.init.aggr]/16). std::array is the canonical
        // case — single `T elems[N]` field, and users write
        // `array{1, 2, 3}` instead of the doubled-brace form.
        std::size_t own_field_count = 0;
        std::size_t elision_field_idx = SIZE_MAX;
        TypePtr elision_field_type;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i < cls->field_origin.size()
                && cls->field_origin[i] != cls) continue;
            if (own_field_count == 0) {
                elision_field_idx = i;
                elision_field_type = cls->fields[i].type;
            }
            ++own_field_count;
        }

        auto block = make_node(IrKind::Block, var_decl_ast);
        block->type = nullptr;

        // 1) Bare VarDecl for the local — interp's default_value will
        // construct the class instance.
        auto vd_node = make_node(IrKind::VarDecl, var_decl_ast);
        vd_node->var_ref = v_ptr;
        block->children.push_back(std::move(vd_node));

        // Brace-elision: own_field_count == 1, the single field is
        // an array, and the init-list has more than one element (the
        // already-canonical `array{ {1, 2, 3} }` form has a single
        // InitList child that the generic per-element loop below
        // handles via the nested-init path the caller may invoke).
        if (own_field_count == 1
            && elision_field_type
            && elision_field_type->kind == TypeKind::Array
            && init_list.children.size() >= 1
            && (init_list.children.size() > 1
                 || (init_list.children[0]
                      && init_list.children[0]->kind != NodeKind::InitList))) {
            // Emit per-element array-subscript Assigns into the
            // class's single array field. Layout:
            //   Assign Subscript(FieldAccess(v, idx), k) = e_k
            const std::uint32_t arr_len = elision_field_type->array.size;
            TypePtr elem_type = elision_field_type->array.elem;
            for (std::size_t k = 0;
                 k < init_list.children.size() && k < arr_len; ++k) {
                const Node* elem = init_list.children[k].get();
                if (!elem) continue;
                auto var_ref = make_node(IrKind::VarRef, *elem);
                var_ref->var_ref = v_ptr;
                var_ref->type = v_ptr->type;
                auto fa = make_node(IrKind::FieldAccess, *elem);
                fa->class_ref = cls;
                fa->field_index =
                    static_cast<std::uint32_t>(elision_field_idx);
                fa->type = elision_field_type;
                fa->children.push_back(std::move(var_ref));
                auto subscript = make_node(IrKind::Subscript, *elem);
                subscript->type = elem_type;
                subscript->children.push_back(std::move(fa));
                {
                    auto idx_const = make_node(IrKind::IntConst, *elem);
                    idx_const->int_value = static_cast<std::int64_t>(k);
                    idx_const->type = module_->types.int_t(32, true);
                    subscript->children.push_back(std::move(idx_const));
                }
                auto value_ir = to_rvalue(lower_expr(*elem));
                if (!value_ir) return nullptr;
                auto assign = make_node(IrKind::Assign, *elem);
                assign->type = elem_type;
                assign->children.push_back(std::move(subscript));
                assign->children.push_back(std::move(value_ir));
                auto stmt = make_node(IrKind::ExprStmt, *elem);
                stmt->children.push_back(std::move(assign));
                block->children.push_back(std::move(stmt));
            }
            return block;
        }

        // 2) Per-element Assigns.
        for (std::size_t k = 0; k < init_list.children.size(); ++k) {
            const Node* elem = init_list.children[k].get();
            if (!elem) continue;
            std::size_t field_idx = 0;
            TypePtr field_type;
            const Node* value_ast = elem;
            if (elem->kind == NodeKind::DesignatedInit) {
                if (elem->children.size() < 2) return nullptr;
                const Node& fname = *elem->children[0];
                if (fname.kind != NodeKind::NameRef) return nullptr;
                if (!own_field_index(fname.text, field_idx, field_type)) {
                    return nullptr;
                }
                value_ast = elem->children[1].get();
            } else {
                if (!positional_field_at(k, field_idx, field_type)) {
                    return nullptr;
                }
            }
            if (!value_ast) return nullptr;

            // Build `FieldAccess(VarRef(v), field_idx)` lvalue.
            auto var_ref = make_node(IrKind::VarRef, *elem);
            var_ref->var_ref = v_ptr;
            var_ref->type = v_ptr->type;

            auto fa = make_node(IrKind::FieldAccess, *elem);
            fa->class_ref = cls;
            fa->field_index = static_cast<std::uint32_t>(field_idx);
            fa->type = field_type;
            fa->children.push_back(std::move(var_ref));

            // Nested array-field init: `T xs[N]` field with an
            // `InitList` value. Expand element-wise as
            // `Subscript(FieldAccess(v, i), k) = value_ast[k]`
            // so the per-slot assignment flows through Subscript
            // (the IR has no class-level array-Assign).
            if (value_ast->kind == NodeKind::InitList
                && field_type
                && field_type->kind == TypeKind::Array) {
                const std::uint32_t arr_len = field_type->array.size;
                TypePtr arr_elem_type = field_type->array.elem;
                for (std::size_t kk = 0;
                     kk < value_ast->children.size() && kk < arr_len;
                     ++kk) {
                    const Node* el = value_ast->children[kk].get();
                    if (!el) continue;
                    auto vr2 = make_node(IrKind::VarRef, *el);
                    vr2->var_ref = v_ptr;
                    vr2->type = v_ptr->type;
                    auto fa2 = make_node(IrKind::FieldAccess, *el);
                    fa2->class_ref = cls;
                    fa2->field_index =
                        static_cast<std::uint32_t>(field_idx);
                    fa2->type = field_type;
                    fa2->children.push_back(std::move(vr2));
                    auto subs = make_node(IrKind::Subscript, *el);
                    subs->type = arr_elem_type;
                    subs->children.push_back(std::move(fa2));
                    auto idx_const = make_node(IrKind::IntConst, *el);
                    idx_const->int_value = static_cast<std::int64_t>(kk);
                    idx_const->type = module_->types.int_t(32, true);
                    subs->children.push_back(std::move(idx_const));
                    auto val_ir = to_rvalue(lower_expr(*el));
                    if (!val_ir) return nullptr;
                    auto assn = make_node(IrKind::Assign, *el);
                    assn->type = arr_elem_type;
                    assn->children.push_back(std::move(subs));
                    assn->children.push_back(std::move(val_ir));
                    auto st = make_node(IrKind::ExprStmt, *el);
                    st->children.push_back(std::move(assn));
                    block->children.push_back(std::move(st));
                }
                continue;
            }

            auto value_ir = to_rvalue(lower_expr(*value_ast));
            if (!value_ir) return nullptr;

            auto assign = make_node(IrKind::Assign, *elem);
            assign->type = field_type;
            assign->children.push_back(std::move(fa));
            assign->children.push_back(std::move(value_ir));

            auto stmt = make_node(IrKind::ExprStmt, *elem);
            stmt->children.push_back(std::move(assign));
            block->children.push_back(std::move(stmt));
        }

        return block;
    }

    // Lower `auto [a, b, …] = init;` per [dcl.struct.bind]. The
    // produced IR is a Block:
    //   1. A hidden `__sb_N` local of the initializer's type — copies
    //      the source value (or binds it as a reference when the
    //      binding-decl uses `auto&` / `const auto&`).
    //   2. One reference-typed local per binding name. Each is
    //      initialised with `AddrOf(FieldAccess(__sb, i))` for class
    //      sources or `AddrOf(Subscript(__sb, i))` for array sources,
    //      so reading / writing the binding flows through to the
    //      element. Bindings stay references uniformly; the source-
    //      level `auto` vs `auto&` distinction is captured by what
    //      `__sb` holds (copy vs reference).
    IrNodePtr lower_structured_binding_decl(const Node& n) {
        if (n.children.size() < 3) {
            return placeholder(n, "structured-binding: missing parts");
        }
        const Node& type_spec = *n.children[0];
        const Node& bracket = *n.children[1];
        const Node& init_ast = *n.children[2];
        if (bracket.kind != NodeKind::BracketGroup) {
            return placeholder(n, "structured-binding: bracket missing");
        }

        // Lower the initializer. For `auto&` / `const auto&` the
        // synthesized `__sb` binds as a reference; for plain `auto`
        // it copies. We detect the reference form by walking the
        // type spec for a ReferenceType wrapper.
        IrNodePtr init_ir = lower_expr(init_ast);
        if (!init_ir) {
            return placeholder(n, "structured-binding: init didn't lower");
        }
        bool wants_ref = type_spec_has_reference(type_spec);
        TypePtr src_type = init_ir->type;
        if (!src_type) {
            return placeholder(n, "structured-binding: init has no type");
        }
        // Resolve the source's class (for aggregate decomposition)
        // or its element type (for array decomposition).
        Class* src_class = nullptr;
        TypePtr array_elem;
        std::uint32_t array_size = 0;
        if (src_type->kind == TypeKind::Struct) {
            src_class = src_type->class_def;
        } else if (src_type->kind == TypeKind::Array) {
            array_elem = src_type->array.elem;
            array_size = src_type->array.size;
            // Arrays aren't value-copyable in cpplet's runtime model
            // (`to_rvalue` decays them to pointers). Force the
            // hidden `__sb` to bind by reference so its storage
            // stays array-shaped and Subscript indexes through it
            // directly. The user-level `auto` vs `auto&` distinction
            // is invisible here — bindings still alias the source.
            wants_ref = true;
        } else {
            return placeholder(n, "structured-binding: source isn't a "
                                   "class aggregate or built-in array");
        }

        auto wrap_block = make_node(IrKind::Block, n);

        // Build the hidden `__sb` local.
        std::string sb_name = "__sb_";
        sb_name.append(std::to_string(temp_counter_++));
        auto sb_var = std::make_unique<Variable>();
        sb_var->name = st_.intern(sb_name);
        sb_var->type = wants_ref
                            ? module_->types.reference_to(src_type)
                            : src_type;
        sb_var->start_loc = n.start_loc;
        sb_var->ast_back = &n;
        Variable* sb_ptr = sb_var.get();
        current_fn_->locals.push_back(std::move(sb_var));
        // Stack-class temps get their dtor run at scope exit — same
        // path the regular `lower_var_decl` walks for class locals.
        if (!wants_ref
            && sb_ptr->type
            && sb_ptr->type->kind == TypeKind::Struct
            && sb_ptr->type->class_def
            && !block_locals_.empty()) {
            block_locals_.back().push_back(sb_ptr);
        }

        // `VarDecl(__sb) = bind/copy of init`.
        auto sb_decl = make_node(IrKind::VarDecl, n);
        sb_decl->var_ref = sb_ptr;
        sb_decl->children.push_back(wants_ref
            ? bind_ref(std::move(init_ir), sb_ptr->type, n)
            : to_rvalue(std::move(init_ir)));
        wrap_block->children.push_back(std::move(sb_decl));

        // For class sources, locate the own-field slots in the
        // class's complete layout — bindings address each in order.
        // `field_origin` is meant to be parallel to `fields` but a
        // partially-materialised template instance can have a
        // shorter `field_origin` vector; bound the iteration to the
        // shorter of the two so the indexed access stays safe.
        std::vector<std::size_t> own_slots;
        if (src_class) {
            const std::size_t n_pair =
                std::min(src_class->fields.size(),
                          src_class->field_origin.size());
            for (std::size_t k = 0; k < n_pair; ++k) {
                if (src_class->field_origin[k] == src_class) {
                    own_slots.push_back(k);
                }
            }
        }

        // Iterate binding names and emit a reference-typed local per
        // position. Each binding's Declaration carries the field's
        // type via `synthesized_type` (set by scope-builder).
        std::size_t bind_idx = 0;
        for (const auto& c : bracket.children) {
            if (!c || c->kind != NodeKind::NameRef) continue;
            // Find the binding's Declaration in scope so we can
            // register the IR Variable in `var_map_` keyed by it.
            Declaration* decl = nullptr;
            if (current_scope_) {
                const auto* hit = current_scope_->find_direct(c->text);
                if (hit) {
                    for (Declaration* d : *hit) {
                        if (d->ast_node == &n) { decl = d; break; }
                    }
                }
            }
            // Element type comes from the source: own-field type for
            // class, element type for array.
            TypePtr elem_type;
            if (src_class) {
                if (bind_idx < own_slots.size()) {
                    elem_type = src_class->fields[own_slots[bind_idx]].type;
                }
            } else if (array_elem) {
                if (bind_idx < array_size) elem_type = array_elem;
            }
            if (!elem_type) {
                ++bind_idx;
                continue;
            }
            TypePtr ref_type = module_->types.reference_to(elem_type);

            auto bvar = std::make_unique<Variable>();
            bvar->name = c->text;
            bvar->type = ref_type;
            bvar->start_loc = c->start_loc;
            bvar->ast_back = &n;
            Variable* bvar_ptr = bvar.get();
            current_fn_->locals.push_back(std::move(bvar));
            if (decl) var_map_[decl] = bvar_ptr;

            // Build `AddrOf(<element-lvalue>)` for the binding's
            // initialiser. Class: FieldAccess on __sb's deref; array:
            // Subscript. The IR-level type on the VarRef matches the
            // shape the interpreter will see after `place_of` auto-
            // derefs a reference — Subscript / FieldAccess branch on
            // this static type to pick the right access path.
            auto sb_ref = make_node(IrKind::VarRef, n);
            sb_ref->var_ref = sb_ptr;
            TypePtr ref_static_type = sb_ptr->type;
            if (ref_static_type
                && ref_static_type->kind == TypeKind::Reference
                && ref_static_type->pointee) {
                ref_static_type = ref_static_type->pointee;
            }
            sb_ref->type = ref_static_type;

            IrNodePtr element;
            if (src_class) {
                auto fa = make_node(IrKind::FieldAccess, n);
                fa->class_ref = src_class;
                fa->field_index = static_cast<std::uint32_t>(
                    own_slots[bind_idx]);
                fa->type = elem_type;
                fa->children.push_back(std::move(sb_ref));
                element = std::move(fa);
            } else {
                auto sub = make_node(IrKind::Subscript, n);
                sub->type = elem_type;
                sub->children.push_back(std::move(sb_ref));
                auto idx = make_node(IrKind::IntConst, n);
                idx->type = module_->types.int_t(32, true);
                idx->int_value = static_cast<std::int64_t>(bind_idx);
                sub->children.push_back(std::move(idx));
                element = std::move(sub);
            }
            auto addr = make_node(IrKind::UnaryOp, n);
            addr->un_op = UnOp::AddrOf;
            addr->type = ref_type;
            addr->children.push_back(std::move(element));

            auto bdecl = make_node(IrKind::VarDecl, n);
            bdecl->var_ref = bvar_ptr;
            bdecl->children.push_back(std::move(addr));
            wrap_block->children.push_back(std::move(bdecl));

            ++bind_idx;
        }
        return wrap_block;
    }

    // True iff `type_spec` has a `ReferenceType` wrapper anywhere
    // along the chain (`auto&`, `auto&&`, `const auto&`).
    static bool type_spec_has_reference(const Node& t) {
        if (t.kind == NodeKind::ReferenceType) return true;
        if (t.kind == NodeKind::QualifiedType
            && !t.children.empty()) {
            return type_spec_has_reference(*t.children[0]);
        }
        return false;
    }

    IrNodePtr lower_expr(const Node& n) {
        switch (n.kind) {
            case NodeKind::IntegerLit: {
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = n.int_value;
                // Honour the lexed suffix: `0u` is unsigned int, `0l`
                // is long, `0ll` is long long. Without this the IR
                // hard-typed every literal as signed int32, so
                // `0x10u << 28` came back as 0x1'0000'0000 instead of
                // wrapping to 0.
                const bool is_unsigned =
                    (n.type_modifiers & kTypeModUnsigned) != 0;
                std::uint8_t bits = 32;
                if (n.type_modifiers & kTypeModLongLong) bits = 64;
                else if (n.type_modifiers & kTypeModLong) bits = 64;
                out->type = module_->types.int_t(bits, !is_unsigned);
                return out;
            }
            case NodeKind::BoolLit: {
                // BoolLit's truth value is carried in keyword_id
                // (True / False) — int_value is unused at the parser
                // side. Reading int_value here would always yield 0.
                auto out = make_node(IrKind::BoolConst, n);
                out->bool_value = (n.keyword_id == KeywordId::True);
                out->type = module_->types.bool_t();
                return out;
            }
            case NodeKind::FloatLit: {
                auto out = make_node(IrKind::FloatConst, n);
                out->float_value = n.float_value;
                out->type = module_->types.float_t(64);
                return out;
            }
            case NodeKind::CharLit: {
                // Character literal — `text` holds the decoded UTF-8
                // bytes (single code unit for ASCII, multi-byte for
                // higher Unicode that we treat as the byte sequence's
                // first cell). Plain `'a'` is `int` per [lex.ccon]/3
                // but cpplet's tree-interp doesn't distinguish int8 vs
                // int32 at the Value level — we keep the canonical
                // `int` type so arithmetic with char operands matches
                // the standard's integer promotion.
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = n.text.empty()
                                  ? 0
                                  : static_cast<std::int64_t>(
                                        static_cast<std::uint8_t>(n.text[0]));
                out->type = module_->types.int_t(32, true);
                return out;
            }
            case NodeKind::NullPtrLit: {
                // `nullptr` literal. Static type is `std::nullptr_t`,
                // implicitly converts to any pointer type via [conv.ptr].
                // We synthesise a `Pointer(Void)` type here; the
                // surrounding context (var-decl / call / return) wraps
                // with `Convert` to the target pointer type when needed.
                auto out = make_node(IrKind::NullPtrConst, n);
                out->type = module_->types.pointer_to(
                    module_->types.void_t());
                return out;
            }
            case NodeKind::StringLit: {
                // `"hello"` / `L"hello"` / `u"hello"` / `U"hello"` /
                // `u8"hello"`. `text` is already lex-decoded (escapes
                // resolved, adjacent literals concatenated) and
                // stored as raw little-endian bytes — one byte per
                // code unit for char / u8, two bytes for char16_t,
                // four bytes for wchar_t (our chosen width) / char32_t.
                // The element type comes from the source prefix
                // stashed on `keyword_id` (see `wrap_token_as_node`
                // and the `string-literal` rule).
                int char_bits = 8;
                bool char_is_signed = true;
                switch (n.keyword_id) {
                    case KeywordId::WCharT:  char_bits = 32; char_is_signed = true;  break;
                    case KeywordId::Char32T: char_bits = 32; char_is_signed = false; break;
                    case KeywordId::Char16T: char_bits = 16; char_is_signed = false; break;
                    case KeywordId::Char8T:  char_bits = 8;  char_is_signed = false; break;
                    case KeywordId::Char:
                    default:                 char_bits = 8;  char_is_signed = true;  break;
                }
                auto out = make_node(IrKind::StringConst, n);
                out->text = n.text;
                // Stash the element width on the IR node so the
                // tree-interp's `StringConst` materialiser knows
                // how many lex bytes to fold into each cell. Reuse
                // `field_index` (an existing uint32_t scratch slot
                // on IrNode) for the bit-width; the materialiser
                // checks the pointee's `int_.bits` first when set
                // and falls back to this when the type lookup
                // misses (defensive).
                out->field_index = static_cast<std::uint32_t>(char_bits);
                TypePtr char_t = module_->types.int_t(char_bits, char_is_signed);
                out->type = module_->types.pointer_to(char_t);
                return out;
            }
            case NodeKind::NameRef:
                return lower_name_ref(n);
            case NodeKind::QualifiedName:
                return lower_qualified_name(n);
            case NodeKind::CastExpr:
            case NodeKind::NamedCast: {
                // `(T)x` / `static_cast<T>(x)` / `const_cast<T>(x)` /
                // `reinterpret_cast<T>(x)`. Most cases are type-only
                // (cv-strips, pointer reinterprets, integral width
                // changes that the tree-interp's int64 payload
                // already covers). For the narrow case of integer ⇄
                // floating-point conversion we DO need a runtime
                // conversion so subsequent arithmetic picks the
                // right path — `static_cast<long long>(3.14)` must
                // land as the integer `3` not the float `3.14`.
                // Wrap in `IrKind::Convert` only when the kind
                // actually changes; otherwise return the operand
                // with the cast's result type stamped on top.
                if (n.children.size() < 2) {
                    return placeholder(n, "cast: missing parts");
                }
                TypePtr target_type = lower_type(*n.children[0]);
                // Reference target (`static_cast<T&&>(lvalue)` /
                // `static_cast<const T&>(lvalue)`): the result is a
                // bound reference, not a value read. Route the
                // operand through `bind_ref` so the IR carries an
                // honest `Value*` payload (AddrOf of the lvalue) —
                // the move ctor's reference param needs this to
                // mean "share storage with the source", not "copy
                // the source's value".
                if (target_type
                    && target_type->kind == TypeKind::Reference) {
                    IrNodePtr operand_lv = lower_expr(*n.children[1]);
                    if (!operand_lv) {
                        return placeholder(n, "cast: operand didn't lower");
                    }
                    return bind_ref(std::move(operand_lv), target_type, n);
                }
                IrNodePtr inner = to_rvalue(lower_expr(*n.children[1]));
                if (!inner) return placeholder(n, "cast: operand didn't lower");
                if (!target_type) return inner;
                // `__builtin_bit_cast`-routed shape carries
                // `n.int_value == 1` (set in intrinsics.cpp's fold).
                // Always emit a Convert with the same marker so the
                // tree-interp eval does bit-pattern reinterpretation
                // rather than value-preserving conversion. The
                // standard `bit_cast` rule (same sizeof on both sides)
                // is enforced at sema time by the user — here we just
                // thread the marker through.
                if (n.int_value == 1) {
                    auto cv = make_node(IrKind::Convert, n);
                    cv->type = target_type;
                    cv->int_value = 1;
                    cv->children.push_back(std::move(inner));
                    return cv;
                }
                const bool target_is_fp =
                    target_type->kind == TypeKind::Float;
                const bool target_is_int =
                    target_type->kind == TypeKind::Int
                    || target_type->kind == TypeKind::Bool;
                const bool target_is_bool_strict =
                    target_type->kind == TypeKind::Bool;
                const bool target_is_int_strict =
                    target_type->kind == TypeKind::Int;
                const bool inner_is_fp =
                    inner->type && inner->type->kind == TypeKind::Float;
                const bool inner_is_int =
                    inner->type
                    && (inner->type->kind == TypeKind::Int
                         || inner->type->kind == TypeKind::Bool);
                const bool inner_is_bool_strict =
                    inner->type && inner->type->kind == TypeKind::Bool;
                const bool inner_is_int_strict =
                    inner->type && inner->type->kind == TypeKind::Int;
                if ((target_is_fp && inner_is_int)
                    || (target_is_int && inner_is_fp)
                    || (target_is_int_strict && inner_is_bool_strict)
                    || (target_is_bool_strict && inner_is_int_strict)) {
                    // Bool ↔ Int crossings need the Convert too —
                    // [conv.prom]/6 promotes `bool` to `int` with
                    // `false → 0, true → 1`. Without the wrap the
                    // interp would stuff a Bool payload into an Int
                    // slot. CB-37.
                    auto cv = make_node(IrKind::Convert, n);
                    cv->type = target_type;
                    cv->children.push_back(std::move(inner));
                    return cv;
                }
                // Int-to-int signedness / width adjust: when target
                // and inner are both Int but differ in bit-width or
                // signedness, emit a Convert so the interp can mask
                // the int64 payload into the target's range.
                // Required for `(unsigned char)c1 < (unsigned char)c2`
                // (char_traits<char>::lt's standard "compare as
                // unsigned" idiom for bytes ≥ 0x80) — without the
                // Convert, the cast was a no-op type-restamp and the
                // comparison ran with the signed-char int64 payload.
                if (target_type->kind == TypeKind::Int
                    && inner->type
                    && inner->type->kind == TypeKind::Int
                    && (inner->type->int_.bits != target_type->int_.bits
                        || inner->type->int_.sgn != target_type->int_.sgn)) {
                    auto cv = make_node(IrKind::Convert, n);
                    cv->type = target_type;
                    cv->children.push_back(std::move(inner));
                    return cv;
                }
                inner->type = target_type;
                return inner;
            }
            case NodeKind::ReflectionExpr: {
                // C1 Tier 1+. `^^X` produces a `std::meta::info`
                // prvalue. The runtime payload is the
                // `^^X`-site's id in the SymbolTable's reflection
                // registry (set by `fold_reflection_operator`,
                // stashed on `n.int_value`). At AST-fold time,
                // metafunctions still read identity from
                // `n.resolved_decl` directly; the id is consulted
                // only when a metafunction's argument is a non-
                // literal info (variable / function-result info).
                //
                // `info` is a class with a single `int id_` field;
                // emitting the id as a plain IntConst here works
                // because the var-decl-from-prvalue path stores the
                // int into the struct's first slot (single-field
                // layout). When `info` grows additional fields, we
                // switch to a struct-shaped IR literal.
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = n.int_value;
                out->type = module_->types.int_t(32, true);
                return out;
            }
            case NodeKind::ThisExpr: {    // `this` inside a method body resolves to the
                // synthetic `this` parameter (a `Pointer(Struct(C))`
                // local set up by `collect_one_function`).
                if (!this_var_) return placeholder(n, "this outside a method");
                auto out = make_node(IrKind::VarRef, n);
                out->var_ref = this_var_;
                out->type = this_var_->type;
                return out;
            }
            case NodeKind::BinaryOp:
                return lower_binary_op(n);
            case NodeKind::UnaryOp:
            case NodeKind::PostfixUnaryOp:
                return lower_unary_op(n);
            case NodeKind::CallExpr:
                return lower_call_expr(n);
            case NodeKind::MemberAccess:
                return lower_member_access(n);
            case NodeKind::SubscriptExpr:
                return lower_subscript_expr(n);
            case NodeKind::NewExpr:
                return lower_new_expr(n);
            case NodeKind::DeleteExpr:
                return lower_delete_expr(n);
            case NodeKind::ParenExpr:
                if (!n.children.empty() && n.children[0]) {
                    return lower_expr(*n.children[0]);
                }
                return placeholder(n, "empty paren-expr");
            case NodeKind::LambdaExpr: {
                // `lower_lambdas` synthesizes a closure class for each
                // LambdaExpr and tags the expr with the class name in
                // `n.text`. The lambda value itself is a prvalue
                // construction of that class — fields are filled from
                // the capture list. For an empty `[]` capture this is
                // a default-construct. Captures by-value / by-ref are
                // not yet plumbed here.
                if (n.text.empty()) {
                    return placeholder(n, "lambda: no synth class");
                }
                LookupRequest req;
                req.path = {n.text};
                req.from_scope = current_scope_
                    ? current_scope_ : const_cast<Scope*>(&st_.root());
                req.kind = LookupKind::Ordinary;
                LookupResult res = lookup(st_, req);
                if (!res.found_any() || res.is_ambiguous
                    || res.candidates.size() != 1) {
                    return placeholder(n, "lambda: closure class not found");
                }
                const Declaration* d = res.candidates.front();
                if (!d || !d->ast_node) {
                    return placeholder(n, "lambda: closure decl missing");
                }
                auto cls_it = class_ast_to_ir_.find(d->ast_node);
                if (cls_it == class_ast_to_ir_.end()) {
                    return placeholder(n, "lambda: closure IR not built");
                }
                Class* cls = cls_it->second;
                TypePtr ct = module_->types.struct_of(cls);
                auto out = make_node(IrKind::Construct, n);
                out->class_ref = cls;
                out->type = ct;
                // Pass capture values aligned with the closure's
                // own-field order. The CaptureList sits at
                // `n.children[0]`; `bind_capture_types` laid out one
                // field per capture entry in the same order. For
                // `[this]`, the corresponding value is the enclosing
                // method's `this` pointer (a VarRef on `this_var_`);
                // for `[x]` value capture, the outer variable's
                // rvalue. By-reference (`[&x]`) and init captures
                // (`[v = expr]`) aren't routed yet.
                const Node* cap_list = (n.children.empty()
                                          || !n.children[0])
                    ? nullptr : n.children[0].get();
                if (cap_list
                    && cap_list->kind == NodeKind::CaptureList) {
                    const std::size_t own_field_count = [&]{
                        std::size_t k = 0;
                        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                            if (i < cls->field_origin.size()
                                && cls->field_origin[i] != cls) continue;
                            ++k;
                        }
                        return k;
                    }();
                    out->children.reserve(own_field_count);
                    std::size_t filled = 0;
                    for (const auto& cap_ptr : cap_list->children) {
                        if (!cap_ptr) continue;
                        const Node& cap = *cap_ptr;
                        if (filled >= own_field_count) break;
                        // C++20 pack capture: after pack expansion
                        // a single Capture holds N NameRef children
                        // (`vs_0`, `vs_1`, … from the original
                        // `[vs...]`). Each maps to a separate closure
                        // field. Lower one Construct arg per child
                        // by VarRef on the outer-named variable.
                        // The per-instance closure synthesis in
                        // `instantiate.cpp` paired field names with
                        // these NameRef texts.
                        //
                        // Disambiguator vs init-captures `[v = x]`
                        // (also two-NameRef Capture shape): for an
                        // init-capture the first child is the
                        // field-name NameRef pinned at the closure
                        // class's own field Declaration. Pack
                        // expansion leaves NameRefs pointing at
                        // outer-scope Variable decls instead, so
                        // checking `children[0]->resolved_decl`'s
                        // owning scope tells the two apart.
                        // The parser marks pack-source Captures with
                        // `punct_id = Ellipsis`; that survives the
                        // substitution that expands `xs...` into N
                        // NameRef children, so we can spot pack
                        // captures even after expansion.
                        if (cap.keyword_id != KeywordId::This
                            && cap.punct_id == PunctuatorId::Ellipsis
                            && cap.children.size() >= 1
                            && std::all_of(cap.children.begin(),
                                            cap.children.end(),
                                            [](const NodePtr& p) {
                                                return p && p->kind
                                                    == NodeKind::NameRef;
                                            })) {
                            // Pack-init capture (`[args = vs...]`)
                            // also has Ellipsis punct_id but with a
                            // leading field-name NameRef. The parser
                            // stashes the pack name on `cap.text`
                            // for pack-init Captures; we skip the
                            // first child in that case and use the
                            // remaining children as Construct args.
                            std::size_t start_idx =
                                cap.text.empty() ? 0 : 1;
                            for (std::size_t ci = start_idx;
                                 ci < cap.children.size(); ++ci) {
                                const auto& nm_ptr = cap.children[ci];
                                if (filled >= own_field_count) break;
                                if (!nm_ptr) continue;
                                const Node& nm = *nm_ptr;
                                Variable* outer_var = nullptr;
                                if (current_scope_) {
                                    for (Scope* s = current_scope_;
                                         s != nullptr; s = s->parent) {
                                        const auto* decls =
                                            s->find_direct(nm.text);
                                        if (!decls) continue;
                                        for (Declaration* dd : *decls) {
                                            if (dd->kind != DeclKind::Variable)
                                                continue;
                                            if (dd->owning_scope
                                                && dd->owning_scope->kind
                                                     == ScopeKind::Class)
                                                continue;
                                            auto it = var_map_.find(dd);
                                            if (it != var_map_.end()) {
                                                outer_var = it->second;
                                                break;
                                            }
                                        }
                                        if (outer_var) break;
                                    }
                                }
                                if (outer_var) {
                                    auto vr = make_node(IrKind::VarRef, n);
                                    vr->var_ref = outer_var;
                                    vr->type = outer_var->type;
                                    out->children.push_back(
                                        to_rvalue(std::move(vr)));
                                } else {
                                    out->children.push_back(nullptr);
                                }
                                ++filled;
                            }
                            continue;
                        }
                        if (cap.keyword_id == KeywordId::This) {
                            // Outer this — emit a VarRef rvalue on
                            // the current method's `this_var_`. If
                            // we're not inside a method, leave the
                            // slot null (Construct uses default-init).
                            // `[*this]` (cap.is_pack true) wants the
                            // OBJECT, not the pointer; we deref the
                            // outer-this pointer to land on the
                            // value.
                            // Nested-lambda case: when the enclosing
                            // method's `this` is itself a closure
                            // (`this_var_` points at an outer
                            // closure class that has its own
                            // `__this` field), forward THAT field —
                            // the user-visible "outer this" lives
                            // there, not in the closure pointer
                            // itself. Without this, an inner
                            // `[this]` capture inside a
                            // `[this]`-capturing lambda would
                            // receive the outer closure pointer
                            // (`__lambda_X*`) which doesn't match
                            // the inner closure's `__this` field
                            // type (`EnclosingClass*`).
                            if (this_var_ && this_var_->type
                                && this_var_->type->kind == TypeKind::Pointer
                                && this_var_->type->pointee
                                && this_var_->type->pointee->kind
                                     == TypeKind::Struct
                                && this_var_->type->pointee->class_def) {
                                Class* cur_cls =
                                    this_var_->type->pointee->class_def;
                                std::size_t this_field_idx = SIZE_MAX;
                                for (std::size_t i = 0;
                                     i < cur_cls->fields.size(); ++i) {
                                    if (i < cur_cls->field_origin.size()
                                        && cur_cls->field_origin[i]
                                             != cur_cls) continue;
                                    if (cur_cls->fields[i].name == "__this") {
                                        this_field_idx = i;
                                        break;
                                    }
                                }
                                if (this_field_idx != SIZE_MAX) {
                                    auto self_ref = make_node(IrKind::VarRef, n);
                                    self_ref->var_ref = this_var_;
                                    self_ref->type = this_var_->type;
                                    auto deref = make_node(IrKind::UnaryOp, n);
                                    deref->un_op = UnOp::Deref;
                                    deref->type = this_var_->type->pointee;
                                    deref->children.push_back(
                                        to_rvalue(std::move(self_ref)));
                                    auto fa = make_node(IrKind::FieldAccess, n);
                                    fa->class_ref = cur_cls;
                                    fa->field_index =
                                        static_cast<std::uint32_t>(
                                            this_field_idx);
                                    fa->type =
                                        cur_cls->fields[this_field_idx].type;
                                    fa->children.push_back(std::move(deref));
                                    out->children.push_back(
                                        to_rvalue(std::move(fa)));
                                    ++filled;
                                    continue;
                                }
                            }
                            if (this_var_) {
                                auto vr = make_node(IrKind::VarRef, n);
                                vr->var_ref = this_var_;
                                vr->type = this_var_->type;
                                if (cap.is_pack
                                    && this_var_->type
                                    && this_var_->type->kind
                                         == TypeKind::Pointer
                                    && this_var_->type->pointee) {
                                    // `[*this]` — store the object
                                    // by value. Deref the outer-this
                                    // pointer so the construct arg is
                                    // the lvalue object, which
                                    // `to_rvalue` then copies into the
                                    // closure's field.
                                    auto deref = make_node(IrKind::UnaryOp, n);
                                    deref->un_op = UnOp::Deref;
                                    deref->type = this_var_->type->pointee;
                                    deref->children.push_back(
                                        to_rvalue(std::move(vr)));
                                    out->children.push_back(
                                        to_rvalue(std::move(deref)));
                                } else {
                                    out->children.push_back(
                                        to_rvalue(std::move(vr)));
                                }
                            } else {
                                out->children.push_back(nullptr);
                            }
                            ++filled;
                            continue;
                        }
                        if (cap.children.empty()) continue;
                        const Node& cap_name = *cap.children[0];
                        if (cap_name.kind != NodeKind::NameRef) continue;
                        // Init-capture `[v = expr]` / `[&v = expr]`
                        // — lower the expr. For by-ref init the
                        // closure field is a Reference; we need to
                        // bind to the expr's lvalue rather than
                        // rvalue-load it.
                        if (cap.children.size() >= 2 && cap.children[1]) {
                            IrNodePtr init_ir = lower_expr(*cap.children[1]);
                            if (cap.is_pack) {
                                // Same field-type lookup as in plain
                                // ref capture below.
                                TypePtr ref_t;
                                std::size_t target_field =
                                    out->children.size();
                                std::size_t k = 0;
                                for (std::size_t i = 0;
                                     i < cls->fields.size(); ++i) {
                                    if (i < cls->field_origin.size()
                                        && cls->field_origin[i]
                                             != cls) continue;
                                    if (k == target_field) {
                                        ref_t = cls->fields[i].type;
                                        break;
                                    }
                                    ++k;
                                }
                                if (ref_t
                                    && ref_t->kind == TypeKind::Reference) {
                                    out->children.push_back(
                                        bind_ref(std::move(init_ir),
                                                  ref_t, n));
                                    ++filled;
                                    continue;
                                }
                            }
                            out->children.push_back(
                                to_rvalue(std::move(init_ir)));
                            ++filled;
                            continue;
                        }
                        // Plain by-value `[x]` or by-ref `[&x]`
                        // capture. Lookup the OUTER `x` directly —
                        // `cap_name`'s `resolved_decl` was pinned at
                        // the closure's own field (the lambda's body
                        // scope shadows the outer name with the
                        // field), so we can't rely on
                        // `lower_expr(cap_name)` here. Walk the scope
                        // chain starting at the lambda's enclosing
                        // scope and pick the first Variable
                        // declaration in our var_map.
                        //
                        // Nested-lambda twist: when this lambda is
                        // being constructed inside another lambda's
                        // `operator()`, the outer's locals don't
                        // exist anymore — only the outer closure's
                        // fields do. We synthesize `this->field` as
                        // the source instead of `VarRef(outer_var)`.
                        if (current_scope_) {
                            IrNodePtr src_lvalue;
                            TypePtr src_type;
                            for (Scope* s = current_scope_; s != nullptr;
                                 s = s->parent) {
                                const auto* decls = s->find_direct(cap_name.text);
                                if (!decls) continue;
                                bool stopped = false;
                                for (Declaration* dd : *decls) {
                                    if (dd->kind != DeclKind::Variable) continue;
                                    if (dd->owning_scope
                                        && dd->owning_scope->kind
                                             == ScopeKind::Class) {
                                        // Found in an enclosing
                                        // closure class — read the
                                        // field through `this`. Only
                                        // applies when `this_var_`
                                        // points at this very class.
                                        if (!this_var_ || !this_var_->type
                                            || this_var_->type->kind
                                                 != TypeKind::Pointer
                                            || !this_var_->type->pointee
                                            || this_var_->type->pointee->kind
                                                 != TypeKind::Struct) continue;
                                        Class* this_cls =
                                            this_var_->type->pointee->class_def;
                                        if (!this_cls) continue;
                                        // Confirm `this_cls` corresponds
                                        // to the class scope holding
                                        // this declaration.
                                        auto cit = class_ast_to_ir_.find(
                                            dd->owning_scope->ast_node);
                                        if (cit == class_ast_to_ir_.end()
                                            || cit->second != this_cls) continue;
                                        // Find the field index by name.
                                        std::size_t fidx = SIZE_MAX;
                                        TypePtr ftype;
                                        for (std::size_t i = 0;
                                             i < this_cls->fields.size(); ++i) {
                                            if (i < this_cls->field_origin.size()
                                                && this_cls->field_origin[i]
                                                     != this_cls) continue;
                                            if (this_cls->fields[i].name
                                                  == cap_name.text) {
                                                fidx = i;
                                                ftype = this_cls->fields[i].type;
                                                break;
                                            }
                                        }
                                        if (fidx == SIZE_MAX) continue;
                                        auto self_ref = make_node(IrKind::VarRef, n);
                                        self_ref->var_ref = this_var_;
                                        self_ref->type = this_var_->type;
                                        auto deref = make_node(IrKind::UnaryOp, n);
                                        deref->un_op = UnOp::Deref;
                                        deref->type = this_var_->type->pointee;
                                        deref->children.push_back(
                                            to_rvalue(std::move(self_ref)));
                                        auto fa = make_node(IrKind::FieldAccess, n);
                                        fa->class_ref = this_cls;
                                        fa->field_index =
                                            static_cast<std::uint32_t>(fidx);
                                        fa->type = ftype;
                                        fa->children.push_back(std::move(deref));
                                        src_lvalue = std::move(fa);
                                        src_type = ftype;
                                        stopped = true;
                                        break;
                                    }
                                    auto it = var_map_.find(dd);
                                    if (it != var_map_.end()) {
                                        Variable* outer_var = it->second;
                                        auto vr = make_node(IrKind::VarRef, n);
                                        vr->var_ref = outer_var;
                                        vr->type = outer_var->type;
                                        src_lvalue = std::move(vr);
                                        src_type = outer_var->type;
                                        stopped = true;
                                        break;
                                    }
                                }
                                if (stopped) break;
                            }
                            if (src_lvalue) {
                                IrNodePtr vr = std::move(src_lvalue);
                                // By-ref capture (`[&x]`) — bind the
                                // closure's reference field to the
                                // outer variable's storage. `bind_ref`
                                // takes the lvalue's address and types
                                // it as the field's Reference type.
                                if (cap.is_pack) {
                                    TypePtr ref_t;
                                    // The matching field's type lives
                                    // on the IR Class. Find it by
                                    // position — the i-th own-field
                                    // matches the i-th non-`this`
                                    // capture in order.
                                    std::size_t target_field =
                                        out->children.size();
                                    std::size_t k = 0;
                                    for (std::size_t i = 0;
                                         i < cls->fields.size(); ++i) {
                                        if (i < cls->field_origin.size()
                                            && cls->field_origin[i]
                                                 != cls) continue;
                                        if (k == target_field) {
                                            ref_t = cls->fields[i].type;
                                            break;
                                        }
                                        ++k;
                                    }
                                    if (ref_t
                                        && ref_t->kind
                                             == TypeKind::Reference) {
                                        out->children.push_back(
                                            bind_ref(std::move(vr),
                                                      ref_t, n));
                                    } else {
                                        out->children.push_back(
                                            to_rvalue(std::move(vr)));
                                    }
                                    ++filled;
                                    continue;
                                }
                                out->children.push_back(
                                    to_rvalue(std::move(vr)));
                                ++filled;
                                continue;
                            }
                        }
                        // Fallback: leave the slot null so default-
                        // init runs. Reference captures land here.
                        out->children.push_back(nullptr);
                        ++filled;
                    }
                }
                return out;
            }
            case NodeKind::TernaryExpr: {
                if (n.children.size() < 3) {
                    return placeholder(n, "ternary missing operand");
                }
                auto cond = to_rvalue(lower_expr(*n.children[0]));
                auto then_e = to_rvalue(lower_expr(*n.children[1]));
                auto else_e = to_rvalue(lower_expr(*n.children[2]));
                auto out = make_node(IrKind::Ternary, n);
                // The arms' types may differ formally (e.g. one is
                // `int` and the other is a class with an implicit
                // conversion); cpplet's IR doesn't model the C++
                // "common type" yet, so we copy the `then` arm's
                // type as the result type. Tests in this stage
                // (factorial-ternary recursion, `is_constant_evaluated`)
                // always have homogeneous arm types.
                out->type = then_e ? then_e->type : nullptr;
                out->children.push_back(std::move(cond));
                out->children.push_back(std::move(then_e));
                out->children.push_back(std::move(else_e));
                return out;
            }
            case NodeKind::SizeofType:
            case NodeKind::SizeofExpr: {
                // `sizeof(T)` / `sizeof expr` — fold to an `IntConst`
                // carrying the static byte-size of the operand's
                // type. Tree-interp wouldn't have a value-of-type
                // operation otherwise, and the result is required at
                // compile time anyway (per [expr.sizeof]/1 the
                // operand is an unevaluated operand). Sized using
                // ir::Type's bit-width — `sizeof_of(TypePtr)`
                // returns `bits/8` for Int/Float/Bool, the pointer
                // size for Pointer/Reference, and the array-flat
                // size for Array. Struct sizes are deferred (the
                // Class layout pass isn't wired here yet); a
                // pessimistic 1 keeps the result well-defined for
                // `sizeof(T) >= N` probes without lying about
                // larger-than-N (the static_assert that needs an
                // exact value would fail in real C++ too on
                // arbitrary cv-qual / packed configurations).
                if (n.children.empty()) return placeholder(n, "sizeof: empty");
                TypePtr operand_type = nullptr;
                if (n.kind == NodeKind::SizeofType) {
                    operand_type = lower_type(*n.children[0]);
                } else {
                    // Parser ambiguity: `sizeof(Empty)` produces
                    // SizeofExpr(NameRef Empty) because `(Empty)`
                    // first folds into a ParenExpr (single expr),
                    // even when `Empty` resolves to a Type. Detect
                    // that case here — when the operand is a
                    // NameRef / QualifiedName whose `resolved_decl`
                    // names a `DeclKind::Type` / `TypeAlias` — and
                    // re-route through `lower_type` instead of
                    // failing the expr lowering on a type name.
                    const Node& op = *n.children[0];
                    auto type_decl_of = [](const Node& nm) -> const Declaration* {
                        const Declaration* d = nm.resolved_decl;
                        if (!d && nm.kind == NodeKind::QualifiedName
                            && !nm.children.empty()
                            && nm.children.back()) {
                            d = nm.children.back()->resolved_decl;
                        }
                        return d;
                    };
                    if ((op.kind == NodeKind::NameRef
                          || op.kind == NodeKind::QualifiedName)
                        && type_decl_of(op)
                        && (type_decl_of(op)->kind == DeclKind::Type
                             || type_decl_of(op)->kind == DeclKind::TypeAlias)) {
                        operand_type = lower_type(op);
                    } else if (op.kind == NodeKind::BuiltinType
                               || op.kind == NodeKind::TemplateId
                               || op.kind == NodeKind::PointerType
                               || op.kind == NodeKind::ReferenceType
                               || op.kind == NodeKind::ArrayType
                               || op.kind == NodeKind::QualifiedType) {
                        // Post-substitution sizeof shape: `sizeof(T)`
                        // inside a template body parses as
                        // `SizeofExpr(NameRef T)`, then substitute
                        // rewrites the NameRef into the bound type's
                        // AST — BuiltinType, TemplateId, etc. The
                        // operand is a type, not an expression, so
                        // route through `lower_type` directly.
                        operand_type = lower_type(op);
                    } else {
                        IrNodePtr operand_ir = lower_expr(op);
                        if (operand_ir) operand_type = operand_ir->type;
                    }
                }
                if (!operand_type) return placeholder(n, "sizeof: type unresolved");
                std::int64_t bytes = sizeof_of_type(operand_type);
                if (bytes < 0) return placeholder(n, "sizeof: type size unknown");
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = bytes;
                // `sizeof` yields `std::size_t` ([expr.sizeof]/6).
                // cpplet's tree-interp folds size_t as 64-bit
                // unsigned; we use that for the result.
                out->type = module_->types.int_t(64, false);
                return out;
            }
            case NodeKind::InitList: {
                // V1 brace-init: only the single-element shape
                // `T name{expr};` is honoured at the expression
                // level — equivalent to `T name = expr;`. Empty
                // `{}` falls back to default-init (no IR node;
                // caller treats absent init as zero-init).
                if (n.children.empty()) return nullptr;
                if (n.children.size() == 1 && n.children[0]) {
                    return lower_expr(*n.children[0]);
                }
                return placeholder(n, "multi-element brace-init"
                                       " not yet supported");
            }
            case NodeKind::TemplateId: {
                // Concept-id used as a bool — `std::integral<T>` in
                // a static_assert / `if constexpr` / runtime
                // condition. We resolve the concept via the full
                // `lookup()` machinery (qualified path supported),
                // then evaluate the constraint expression to a
                // BoolConst. Non-concept TemplateIds (class /
                // variable template references) fall through to the
                // default placeholder.
                if (!n.children.empty()) {
                    const Node& head = *n.children[0];
                    const Declaration* concept_decl = nullptr;
                    // Pinned `resolved_decl` on the head wins —
                    // covers the case where a concept-id was
                    // substituted into expression position from a
                    // different namespace (e.g. trait-fold inlines
                    // `__has<T>` from `std::memory` into a user-scope
                    // static_assert; an unqualified lookup from the
                    // use site wouldn't reach the std-internal
                    // concept).
                    if (head.resolved_decl
                        && head.resolved_decl->kind == DeclKind::Concept) {
                        concept_decl = head.resolved_decl;
                    } else if (head.kind == NodeKind::QualifiedName
                               && !head.children.empty()
                               && head.children.back()
                               && head.children.back()->resolved_decl
                               && head.children.back()->resolved_decl->kind
                                       == DeclKind::Concept) {
                        concept_decl = head.children.back()->resolved_decl;
                    }
                    // Fallback: build the lookup path from the head's
                    // NameRef or QualifiedName components.
                    std::vector<std::string_view> path;
                    if (!concept_decl && head.kind == NodeKind::NameRef) {
                        path.push_back(head.text);
                    } else if (!concept_decl
                               && head.kind == NodeKind::QualifiedName) {
                        for (const auto& c : head.children) {
                            if (!c || c->kind != NodeKind::NameRef) {
                                path.clear(); break;
                            }
                            path.push_back(c->text);
                        }
                    }
                    if (!concept_decl && !path.empty()) {
                        LookupRequest req;
                        req.path = std::move(path);
                        req.from_scope =
                            current_scope_ ? current_scope_ : &st_.root();
                        req.kind = LookupKind::Ordinary;
                        LookupResult res = lookup(st_, req);
                        if (res.found_any() && !res.is_ambiguous) {
                            for (const Declaration* d : res.candidates) {
                                if (d->kind == DeclKind::Concept) {
                                    concept_decl = d;
                                    break;
                                }
                            }
                        }
                    }
                    if (concept_decl) {
                        // Pin the resolved concept on the head so
                        // `eval_concept_id` → `lookup_concept`'s
                        // fast-path picks it up. Restore after the
                        // eval — the AST isn't ours to mutate
                        // permanently.
                        Node* mutable_head =
                            const_cast<Node*>(n.children[0].get());
                        const Declaration* saved = mutable_head->resolved_decl;
                        mutable_head->resolved_decl = concept_decl;
                        Node* leaf_mut = nullptr;
                        const Declaration* leaf_saved = nullptr;
                        if (mutable_head->kind == NodeKind::QualifiedName
                            && !mutable_head->children.empty()) {
                            leaf_mut = mutable_head->children.back().get();
                            if (leaf_mut) {
                                leaf_saved = leaf_mut->resolved_decl;
                                leaf_mut->resolved_decl = concept_decl;
                            }
                        }
                        SubstitutionMap empty_m;
                        SubstitutionPackMap empty_p;
                        ConstraintResult cr = evaluate_constraint(
                            n, empty_m, empty_p, st_, current_scope_);
                        mutable_head->resolved_decl = saved;
                        if (leaf_mut) leaf_mut->resolved_decl = leaf_saved;
                        auto out = make_node(IrKind::BoolConst, n);
                        out->bool_value = cr.satisfied;
                        out->type = module_->types.bool_t();
                        return out;
                    }
                }
                return placeholder(n, "unsupported template-id expr");
            }
            case NodeKind::RequiresExpr: {
                // Inline `requires { … }` in an expression slot —
                // `if constexpr (requires { a.x(); })` etc. The
                // requires-expression has no template-param mapping
                // at use site (it stands alone, no outer concept-id
                // wraps it); evaluate against an empty mapping so
                // `eval_requires_expr` runs the body's well-
                // formedness checks against the local scope. The
                // resulting bool folds into a constant the
                // surrounding `if constexpr` can branch on.
                SubstitutionMap empty_m;
                SubstitutionPackMap empty_p;
                ConstraintResult cr = evaluate_constraint(
                    n, empty_m, empty_p, st_, current_scope_);
                auto out = make_node(IrKind::BoolConst, n);
                out->bool_value = cr.satisfied;
                out->type = module_->types.bool_t();
                return out;
            }
            default:
                return placeholder(n, "unsupported expression kind");
        }
    }

    // Recursive AST constexpr evaluator for integral expressions.
    // Used by `fold_constexpr_init` to evaluate trait-style class
    // member initializers like `ratio<N, D>::num` whose substituted
    // bodies mix BinaryOps, TernaryExprs, and calls into other
    // constexpr functions (`std::__ratio_gcd(...)`). Returns the
    // computed value, or `std::nullopt` if the expression doesn't
    // reduce — caller falls back to other folds / placeholders.
    //
    // `vars` carries parameter bindings during function-call
    // recursion (param name → bound int value).
    // `active_calls` guards against runaway constexpr recursion;
    // depth-capped at 64 to bound any pathological case.
    std::optional<std::int64_t> eval_int_constexpr(
        const Node& expr,
        std::unordered_map<std::string_view, std::int64_t>& vars,
        std::unordered_set<const Node*>& active_calls,
        int depth = 0) {
        if (depth > 64) return std::nullopt;
        switch (expr.kind) {
            case NodeKind::IntegerLit:
                return static_cast<std::int64_t>(expr.int_value);
            case NodeKind::BoolLit:
                return expr.keyword_id == KeywordId::True
                    ? std::int64_t{1} : std::int64_t{0};
            case NodeKind::ParenExpr:
                if (expr.children.empty() || !expr.children[0]) {
                    return std::nullopt;
                }
                return eval_int_constexpr(*expr.children[0], vars,
                                            active_calls, depth + 1);
            case NodeKind::UnaryOp: {
                if (expr.children.empty() || !expr.children[0]) {
                    return std::nullopt;
                }
                auto inner = eval_int_constexpr(*expr.children[0], vars,
                                                  active_calls, depth + 1);
                if (!inner) return std::nullopt;
                switch (expr.punct_id) {
                    case PunctuatorId::Minus:        return -*inner;
                    case PunctuatorId::Plus:         return *inner;
                    case PunctuatorId::Tilde:        return ~*inner;
                    case PunctuatorId::LogicalNot:
                        return *inner == 0
                            ? std::int64_t{1} : std::int64_t{0};
                    default: return std::nullopt;
                }
            }
            case NodeKind::BinaryOp: {
                if (expr.children.size() != 2 || !expr.children[0]
                    || !expr.children[1]) return std::nullopt;
                // Short-circuit for `&&` / `||`: don't evaluate RHS
                // unless LHS doesn't decide the result.
                if (expr.punct_id == PunctuatorId::LogicalAnd
                    || expr.punct_id == PunctuatorId::LogicalOr) {
                    auto lhs = eval_int_constexpr(*expr.children[0], vars,
                                                    active_calls, depth + 1);
                    if (!lhs) return std::nullopt;
                    const bool lb = (*lhs != 0);
                    if (expr.punct_id == PunctuatorId::LogicalAnd) {
                        if (!lb) return std::int64_t{0};
                    } else {
                        if (lb)  return std::int64_t{1};
                    }
                    auto rhs = eval_int_constexpr(*expr.children[1], vars,
                                                    active_calls, depth + 1);
                    if (!rhs) return std::nullopt;
                    return (*rhs != 0) ? std::int64_t{1} : std::int64_t{0};
                }
                auto lhs = eval_int_constexpr(*expr.children[0], vars,
                                                active_calls, depth + 1);
                if (!lhs) return std::nullopt;
                auto rhs = eval_int_constexpr(*expr.children[1], vars,
                                                active_calls, depth + 1);
                if (!rhs) return std::nullopt;
                switch (expr.punct_id) {
                    case PunctuatorId::Plus:         return *lhs + *rhs;
                    case PunctuatorId::Minus:        return *lhs - *rhs;
                    case PunctuatorId::Star:         return *lhs * *rhs;
                    case PunctuatorId::Slash:
                        if (*rhs == 0) return std::nullopt;
                        return *lhs / *rhs;
                    case PunctuatorId::Percent:
                        if (*rhs == 0) return std::nullopt;
                        return *lhs % *rhs;
                    case PunctuatorId::Less:
                        return (*lhs <  *rhs) ? 1 : 0;
                    case PunctuatorId::Greater:
                        return (*lhs >  *rhs) ? 1 : 0;
                    case PunctuatorId::LessEqual:
                        return (*lhs <= *rhs) ? 1 : 0;
                    case PunctuatorId::GreaterEqual:
                        return (*lhs >= *rhs) ? 1 : 0;
                    case PunctuatorId::Equal:
                        return (*lhs == *rhs) ? 1 : 0;
                    case PunctuatorId::NotEqual:
                        return (*lhs != *rhs) ? 1 : 0;
                    case PunctuatorId::Amp:          return *lhs & *rhs;
                    case PunctuatorId::Pipe:         return *lhs | *rhs;
                    case PunctuatorId::Caret:        return *lhs ^ *rhs;
                    case PunctuatorId::LeftShift:    return *lhs << *rhs;
                    case PunctuatorId::RightShift:   return *lhs >> *rhs;
                    default: return std::nullopt;
                }
            }
            case NodeKind::TernaryExpr: {
                if (expr.children.size() != 3) return std::nullopt;
                auto cond = eval_int_constexpr(*expr.children[0], vars,
                                                 active_calls, depth + 1);
                if (!cond) return std::nullopt;
                const Node& branch = *cond
                    ? *expr.children[1] : *expr.children[2];
                return eval_int_constexpr(branch, vars, active_calls,
                                            depth + 1);
            }
            case NodeKind::CastExpr:
            case NodeKind::NamedCast:
                // Narrowing-aware integral cast support is overkill
                // for trait initializers; just peel the cast and
                // return the inner value.
                if (expr.children.size() < 2 || !expr.children[1]) {
                    return std::nullopt;
                }
                return eval_int_constexpr(*expr.children[1], vars,
                                            active_calls, depth + 1);
            case NodeKind::NameRef: {
                // Local param binding first (from a call recursion's
                // frame): direct text match.
                if (auto it = vars.find(expr.text); it != vars.end()) {
                    return it->second;
                }
                // Bound to a constexpr Variable (e.g. another class-
                // scope static const, or a free constexpr global)?
                // Recurse on its init.
                if (expr.resolved_decl
                    && expr.resolved_decl->kind == DeclKind::Variable
                    && expr.resolved_decl->is_constexpr
                    && expr.resolved_decl->ast_node) {
                    const Node& vd = *expr.resolved_decl->ast_node;
                    if (vd.kind == NodeKind::VarDecl
                        && vd.children.size() >= 3
                        && vd.children[2]) {
                        // Fresh `vars` map for the nested init —
                        // class-scope statics aren't function params.
                        std::unordered_map<std::string_view, std::int64_t>
                            fresh;
                        return eval_int_constexpr(*vd.children[2], fresh,
                                                    active_calls,
                                                    depth + 1);
                    }
                }
                return std::nullopt;
            }
            case NodeKind::QualifiedName: {
                // `Cls<args>::name` / `ns::name` to a constexpr static
                // var. Use the leaf's `resolved_decl` (set during
                // name-resolution) to find the underlying Variable
                // Declaration, then recurse on its init.
                if (expr.children.empty()) return std::nullopt;
                const Node& leaf = *expr.children.back();
                const Declaration* d = leaf.resolved_decl
                    ? leaf.resolved_decl : expr.resolved_decl;
                if (!d || d->kind != DeclKind::Variable
                    || !d->is_constexpr || !d->ast_node) {
                    return std::nullopt;
                }
                const Node& vd = *d->ast_node;
                if (vd.kind != NodeKind::VarDecl
                    || vd.children.size() < 3
                    || !vd.children[2]) return std::nullopt;
                std::unordered_map<std::string_view, std::int64_t> fresh;
                return eval_int_constexpr(*vd.children[2], fresh,
                                            active_calls, depth + 1);
            }
            case NodeKind::CallExpr: {
                // `f(args)` where `f` resolves to a constexpr function
                // with a `return EXPR;` body. Substitute args by name
                // into a fresh `vars` frame and recurse on the return
                // expression.
                if (expr.children.size() != 2 || !expr.children[0]
                    || !expr.children[1]) return std::nullopt;
                const Node& callee = *expr.children[0];
                const Declaration* fn = nullptr;
                if (callee.kind == NodeKind::NameRef) {
                    fn = callee.resolved_decl;
                } else if (callee.kind == NodeKind::QualifiedName
                            && !callee.children.empty()
                            && callee.children.back()) {
                    fn = callee.children.back()->resolved_decl;
                    if (!fn) fn = callee.resolved_decl;
                }
                if (!fn || fn->kind != DeclKind::Function
                    || !fn->ast_node) return std::nullopt;
                const Node& fdef = *fn->ast_node;
                if (fdef.kind != NodeKind::FuncDef
                    || fdef.children.size() < 4) return std::nullopt;
                // Recursion guard: at most 64 active call frames of
                // the SAME FuncDef are tolerated (gcd / Euclidean
                // chains terminate well within this), but flag a
                // loop by tracking active call sets.
                if (active_calls.count(&fdef) > 64) return std::nullopt;
                const Node& params = *fdef.children[2];
                const Node& body = *fdef.children[3];
                if (params.kind != NodeKind::ParamList
                    || body.kind != NodeKind::Block) return std::nullopt;
                const Node& args = *expr.children[1];
                if (args.kind != NodeKind::ArgList) return std::nullopt;
                if (args.children.size() != params.children.size()) {
                    return std::nullopt;
                }
                // Build the callee's vars frame by name.
                std::unordered_map<std::string_view, std::int64_t> frame;
                for (std::size_t i = 0; i < params.children.size(); ++i) {
                    const Node& pd = *params.children[i];
                    if (pd.kind != NodeKind::ParamDecl
                        || pd.children.size() < 2
                        || pd.children[1]->kind != NodeKind::NameRef) {
                        return std::nullopt;
                    }
                    auto av = eval_int_constexpr(*args.children[i], vars,
                                                    active_calls, depth + 1);
                    if (!av) return std::nullopt;
                    frame[pd.children[1]->text] = *av;
                }
                // Body shape: `Block(ReturnStmt(EXPR))` — the only
                // shape we evaluate. Multi-statement bodies are out
                // of scope (would need full interp-time evaluation).
                if (body.children.size() != 1
                    || !body.children[0]
                    || body.children[0]->kind != NodeKind::ReturnStmt
                    || body.children[0]->children.empty()
                    || !body.children[0]->children[0]) {
                    return std::nullopt;
                }
                active_calls.insert(&fdef);
                auto r = eval_int_constexpr(
                    *body.children[0]->children[0], frame, active_calls,
                    depth + 1);
                // Remove once — `unordered_set::insert` returns the
                // existing slot for repeated calls but we just want
                // the depth bound; track presence rather than count.
                active_calls.erase(&fdef);
                return r;
            }
            default:
                return std::nullopt;
        }
    }

    // Fold a constexpr-variable's initializer expression into an IR
    // constant node, when the shape is one of a small recognised set
    // of literal-or-cast-of-literal forms. Returns null if the init
    // doesn't reduce to a constant via these shapes — callers fall
    // back to the surrounding placeholder. Bounded by `depth` so a
    // pathological self-referential init (shouldn't be legal, but
    // defend) doesn't recurse forever.
    //
    // Shapes recognised (post-ParenExpr / post-substitute):
    //   IntegerLit / BoolLit / FloatLit               — direct
    //   ParenExpr(inner)                              — peel
    //   UnaryOp(`-` / `+` / `~`, IntegerLit)          — negate / etc.
    //   CastExpr(BuiltinType, inner)                  — type-stamp
    //   CallExpr(BuiltinType, ArgList(inner))         — functional cast
    //   CallExpr(NameRef alias-to-builtin,
    //            ArgList(inner))                      — `size_type(-1)`
    // The functional-cast / CastExpr forms preserve `inner`'s payload
    // but stamp the source-level builtin type on the resulting IR
    // const so downstream comparisons see the right width / signedness.
    IrNodePtr fold_constexpr_init(const Node& init, const Node& loc_src,
                                  int depth = 0) {
        if (depth > 4) return nullptr;
        if (init.kind == NodeKind::ParenExpr) {
            if (init.children.empty() || !init.children[0]) return nullptr;
            return fold_constexpr_init(*init.children[0], loc_src, depth + 1);
        }
        if (init.kind == NodeKind::IntegerLit) {
            auto out = make_node(IrKind::IntConst, loc_src);
            out->int_value = init.int_value;
            out->type = module_->types.int_t(32, true);
            return out;
        }
        if (init.kind == NodeKind::BoolLit) {
            auto out = make_node(IrKind::BoolConst, loc_src);
            out->bool_value = (init.keyword_id == KeywordId::True);
            out->type = module_->types.bool_t();
            return out;
        }
        if (init.kind == NodeKind::FloatLit) {
            auto out = make_node(IrKind::FloatConst, loc_src);
            out->float_value = init.float_value;
            out->type = module_->types.float_t(64);
            return out;
        }
        if (init.kind == NodeKind::UnaryOp
            && !init.children.empty() && init.children[0]
            && (init.punct_id == PunctuatorId::Minus
                || init.punct_id == PunctuatorId::Plus
                || init.punct_id == PunctuatorId::Tilde)) {
            IrNodePtr inner = fold_constexpr_init(*init.children[0], loc_src,
                                                    depth + 1);
            if (!inner || inner->kind != IrKind::IntConst) return nullptr;
            std::int64_t v = inner->int_value;
            switch (init.punct_id) {
                case PunctuatorId::Minus: v = -v; break;
                case PunctuatorId::Plus:           break;
                case PunctuatorId::Tilde: v = ~v; break;
                default: return nullptr;
            }
            inner->int_value = v;
            return inner;
        }
        // Cast / functional-cast to a builtin type — peel and stamp.
        const Node* cast_type = nullptr;
        const Node* cast_arg = nullptr;
        if (init.kind == NodeKind::CastExpr
            && init.children.size() >= 2
            && init.children[0] && init.children[1]) {
            cast_type = init.children[0].get();
            cast_arg = init.children[1].get();
        } else if (init.kind == NodeKind::CallExpr
                   && init.children.size() >= 2
                   && init.children[0] && init.children[1]
                   && init.children[1]->kind == NodeKind::ArgList
                   && init.children[1]->children.size() == 1
                   && init.children[1]->children[0]) {
            cast_type = init.children[0].get();
            cast_arg = init.children[1]->children[0].get();
        }
        if (cast_type && cast_arg) {
            IrNodePtr inner = fold_constexpr_init(*cast_arg, loc_src,
                                                    depth + 1);
            if (!inner) return nullptr;
            TypePtr tgt = lower_type(*cast_type);
            if (tgt) {
                inner->type = tgt;
            }
            return inner;
        }
        // Recursive integral-constexpr fallback: trait-style class
        // member initializers (`ratio<N,D>::num =
        // (N<0?-N:N)*sign*sign / __ratio_gcd(N,D)`) mix BinaryOp,
        // TernaryExpr, and CallExpr into other constexpr functions.
        // None of these shapes are claimed by the literal-only
        // branches above. Try the recursive AST evaluator —
        // succeeds when the expression reduces to a pure integral
        // constant; returns null otherwise. CB-48 deeper half.
        {
            std::unordered_map<std::string_view, std::int64_t> vars;
            std::unordered_set<const Node*> active_calls;
            if (auto v = eval_int_constexpr(init, vars, active_calls)) {
                auto out = make_node(IrKind::IntConst, loc_src);
                out->int_value = *v;
                out->type = module_->types.int_t(32, true);
                return out;
            }
        }
        return nullptr;
    }

    IrNodePtr lower_name_ref(const Node& n) {
        if (!current_scope_) return placeholder(n, "no enclosing scope");
        // Phase-1 binding fast path: when `mark_dependent_names` already
        // captured a non-dependent Declaration on the NameRef, skip
        // ordinary lookup entirely. This is both a perf win and the
        // C++ [temp.res] guarantee that non-dependent names bind once
        // at template definition and don't re-resolve at instance.
        LookupResult res;
        if (n.resolved_decl) {
            res.candidates.push_back(const_cast<Declaration*>(n.resolved_decl));
        } else {
            LookupRequest req;
            req.path = {n.text};
            req.from_scope = current_scope_;
            req.kind = LookupKind::Ordinary;
            res = lookup(st_, req);
        }

        // First-pass: a single ordinary-lookup hit that names a known
        // local / parameter or own class field.
        if (res.candidates.size() == 1) {
            const Declaration* d = res.candidates.front();
            if (d->kind == DeclKind::Enumerator) {
                // Enumerator-as-expression: scope-builder folded the
                // value at registration time.
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = d->enumerator_value;
                out->type = module_->types.int_t(32, true);
                return out;
            }
            if (d->kind == DeclKind::Variable) {
                if (auto it = var_map_.find(d); it != var_map_.end()) {
                    auto out = make_node(IrKind::VarRef, n);
                    out->var_ref = it->second;
                    out->type = it->second->type;
                    return out;
                }
                if (auto it = global_var_map_.find(d);
                    it != global_var_map_.end()) {
                    auto out = make_node(IrKind::GlobalRef, n);
                    out->global_ref = it->second;
                    out->type = it->second->type;
                    return out;
                }
                // Class member found via ordinary lookup (own only).
                if (current_class_ && this_var_
                    && d->ast_node
                    && d->owning_scope
                    && d->owning_scope->kind == ScopeKind::Class) {
                    std::vector<std::size_t> path;
                    bool ambiguous = false;
                    if (find_field(current_class_, n.text, path, ambiguous)) {
                        return synthesize_this_field_access(n, path);
                    }
                }
                // `static constexpr` (or `static const`) class member
                // referenced UNQUALIFIED from inside another member fn
                // body — `return npos;` inside `X::find()` where `X`
                // declares `static constexpr size_type npos = -1;`.
                // The variable isn't in `var_map_` (no per-instance
                // storage) or `global_var_map_` (it's class-scoped),
                // and `find_field` skips statics (they don't occupy a
                // field slot in the layout). Same literal-init fold
                // the QualifiedName path uses for `X::npos`.
                if (d->is_constexpr && d->ast_node) {
                    const Node* vd = d->ast_node;
                    const Node* init = nullptr;
                    const Node* var_type = nullptr;
                    if (vd->kind == NodeKind::VarDecl
                        && vd->children.size() >= 3
                        && vd->children[2]) {
                        init = vd->children[2].get();
                        var_type = vd->children[0].get();
                    }
                    if (init) {
                        // Anchor `current_scope_` to the declaring
                        // class's scope so `fold_constexpr_init` /
                        // `lower_type` lookups of class-scope aliases
                        // (`size_type` etc.) resolve. See the
                        // matching note in `lower_qualified_name`.
                        Scope* saved_scope = current_scope_;
                        if (d->owning_scope) current_scope_ = d->owning_scope;
                        IrNodePtr folded = fold_constexpr_init(*init, n);
                        if (folded && var_type) {
                            if (TypePtr declared = lower_type(*var_type)) {
                                folded->type = declared;
                            }
                        }
                        current_scope_ = saved_scope;
                        if (folded) return folded;
                    }
                }
            }
            // Function name in expression position — function-to-
            // pointer decay per [conv.func]. Yields a `FuncAddr`
            // typed as `Pointer(Function(ret, params))`. Both
            // ordinary calls (`f(x)` — picker downstream rewrites
            // to direct `Call`) and indirect uses (`int(*fp)(int) = f;`,
            // `g(f);` where `g` takes a fn-ptr) flow through this
            // path; the lower_call_expr layer collapses the direct-
            // call case back to a known-callee `Call` so the
            // common path doesn't go indirect.
            if (d->kind == DeclKind::Function && d->ast_node) {
                auto it = fn_ast_to_ir_.find(d->ast_node);
                if (it != fn_ast_to_ir_.end()) {
                    Function* target = it->second;
                    auto out = make_node(IrKind::FuncAddr, n);
                    out->callee = target;
                    std::vector<TypePtr> param_types;
                    param_types.reserve(target->params.size());
                    for (const auto& pv : target->params) {
                        if (pv) param_types.push_back(pv->type);
                    }
                    TypePtr fn_t = module_->types.function_of(
                        target->return_type, std::move(param_types));
                    out->type = module_->types.pointer_to(fn_t);
                    return out;
                }
            }
        }

        // No ad-hoc inherited-member fallback here: `walk_chain` in
        // [`lookup.cpp`](../semantics/lookup.cpp) now walks the
        // transitive `Declaration::bases` chain when entering a Class
        // scope, so the first-pass `find_field` block above already
        // handles inherited names — the resolved Declaration is a
        // base-class member, `find_field` returns its nested-subobject
        // path, and we synthesise the `this->base.field` access. The
        // ambiguity branch surfaces through `LookupResult::is_ambiguous`
        // (set by walk_chain) plus `find_field`'s own diamond detection
        // at the IR level.
        return placeholder(n, "ambiguous or unresolved name");
    }

    // QualifiedName in expression position (`ns::value`, `Cls::s_count`,
    // `E::Red`, `[: ^^ns :]::value` post-splicer-fold). cpplet relies on
    // `mark_dependent_names` to have pinned `resolved_decl` on the
    // QualifiedName (or its leaf NameRef); we route through the leaf's
    // Declaration to dispatch to the right IR shape. Today only the
    // common scalar-yielding kinds are wired — enumerator, builtin-typed
    // constexpr variable; broader globals defer alongside cpplet's
    // GlobalVar IR work.
    IrNodePtr lower_qualified_name(const Node& n) {
        const Declaration* d = n.resolved_decl;
        if (!d && !n.children.empty()) {
            const Node* leaf = n.children.back().get();
            if (leaf) d = leaf->resolved_decl;
        }
        // Multi-step qualified-name fallback. When the resolver
        // couldn't pin `traits<int>::flag::value` end-to-end —
        // typically because the alias `flag` has a dependent body
        // (`typename test_struct<Alloc>::type`) that only grounds
        // out after substitution, AND no `traits<int>` instance
        // was materialised so `walk_chain` saw an unresolvable
        // target — peel a prefix down to a `Struct`-typed
        // `lower_type` result and look up the next component in
        // that class's scope. Mirrors CB-29's primary-template
        // fallback, but on the lower side (the resolver couldn't
        // pin, so we walk the chain ourselves). CB-36.
        if (!d && n.children.size() >= 2
            && n.children.back()
            && n.children.back()->kind == NodeKind::NameRef) {
            // Walk the QualifiedName components left-to-right.
            // Accumulate the lowered class type at each step.
            // For each non-leaf component, look it up in the
            // accumulated class scope; when it's a using-alias to
            // a class type, recurse via `lower_type` on the target
            // to ground out. The leaf gets a direct
            // `find_direct(name)` lookup so static constexpr
            // members like `value` (which `lower_type` wouldn't
            // route to — it returns a TypePtr, not a Declaration)
            // pin a `d` for the existing constexpr-fold path
            // below.
            const Scope* cur_scope = nullptr;
            // First component bootstrap: lower_type returns the
            // class for the head shape. Handles NameRef /
            // QualifiedName / TemplateId heads.
            if (n.children[0]) {
                TypePtr head_t = lower_type(*n.children[0]);
                if (head_t && head_t->kind == TypeKind::Struct
                    && head_t->class_def
                    && head_t->class_def->ast_back) {
                    cur_scope = st_.scope_for(head_t->class_def->ast_back);
                }
            }
            // Intermediate components: each must be a type-bearing
            // member of cur_scope (typedef / using-alias / nested
            // class). Substitute through the alias chain via
            // `lower_type` on the target body.
            for (std::size_t i = 1;
                 cur_scope && i + 1 < n.children.size(); ++i) {
                if (!n.children[i]
                    || n.children[i]->kind != NodeKind::NameRef) {
                    cur_scope = nullptr; break;
                }
                const auto* hit =
                    cur_scope->find_direct(n.children[i]->text);
                if (!hit || hit->empty()) {
                    cur_scope = nullptr; break;
                }
                const Node* target = nullptr;
                for (const Declaration* dd : *hit) {
                    if (!dd || !dd->ast_node) continue;
                    const Node& ad = *dd->ast_node;
                    if (ad.kind == NodeKind::UsingAliasDecl
                        && ad.children.size() >= 2) {
                        target = ad.children[1].get();
                        break;
                    }
                    if (ad.kind == NodeKind::TypedefDecl
                        && ad.children.size() >= 2) {
                        target = ad.children[0].get();
                        break;
                    }
                    if (ad.kind == NodeKind::ClassDecl) {
                        // Nested class — step into its scope
                        // directly.
                        if (dd->introduced_scope) {
                            cur_scope = dd->introduced_scope;
                            if (cur_scope->kind != ScopeKind::Class) {
                                for (const Scope* c : cur_scope->children) {
                                    if (c && c->kind == ScopeKind::Class) {
                                        cur_scope = c; break;
                                    }
                                }
                            }
                        }
                        target = nullptr;
                        break;
                    }
                }
                if (target) {
                    TypePtr step_t = lower_type(*target);
                    if (step_t && step_t->kind == TypeKind::Struct
                        && step_t->class_def
                        && step_t->class_def->ast_back) {
                        cur_scope = st_.scope_for(
                            step_t->class_def->ast_back);
                    } else {
                        cur_scope = nullptr; break;
                    }
                }
            }
            // Leaf lookup: find the static member by name.
            if (cur_scope) {
                const Node& leaf_n = *n.children.back();
                const auto* hit =
                    cur_scope->find_direct(leaf_n.text);
                if (hit && !hit->empty()) {
                    for (Declaration* dd : *hit) {
                        if (!dd) continue;
                        if (dd->kind == DeclKind::Variable
                            && dd->is_constexpr) {
                            d = dd;
                            break;
                        }
                    }
                    if (!d) d = hit->front();
                }
            }
        }
        if (!d) return placeholder(n, "qualified-name: unresolved");
        if (d->kind == DeclKind::Enumerator) {
            auto out = make_node(IrKind::IntConst, n);
            out->int_value = d->enumerator_value;
            out->type = module_->types.int_t(32, true);
            return out;
        }
        // Constexpr / const variable with a simple literal
        // initializer: fold to that literal directly. Covers the
        // common `static constexpr T value = LITERAL;` case used
        // by `bool_constant<…>::value` -style chains and by
        // namespace-scope constexpr ints. We deliberately stay
        // conservative — only `IntegerLit` / `BoolLit` /
        // `FloatLit` / `NullPtrLit` initializers fold here, so a
        // failed fold surfaces a placeholder rather than silently
        // returning a wrong value.
        if (d->kind == DeclKind::Variable && d->is_constexpr
            && d->ast_node) {
            const Node* vd = d->ast_node;
            const Node* init = nullptr;
            const Node* var_type = nullptr;
            if (vd->kind == NodeKind::VarDecl
                && vd->children.size() >= 3
                && vd->children[2]) {
                init = vd->children[2].get();
                var_type = vd->children[0].get();
            }
            if (init) {
                // The init / var_type may reference class-scope
                // aliases (`using size_type = unsigned long;` then
                // `static constexpr size_type npos = size_type(-1);`).
                // Lookups inside `fold_constexpr_init` / `lower_type`
                // resolve names via `current_scope_`; pin it to the
                // declaring class's scope while folding, then restore.
                // Without this, `X<int>::npos` accessed from `main`
                // can't see `size_type` and the fold returns null —
                // surfacing as "call target unresolved" / "qualified-
                // name: unresolved" on every `static constexpr T name
                // = T(literal);` in a class template, blocking
                // `<string_view>::npos` and the rest of CB-32.
                Scope* saved_scope = current_scope_;
                if (d->owning_scope) current_scope_ = d->owning_scope;
                IrNodePtr folded = fold_constexpr_init(*init, n);
                if (folded && var_type) {
                    if (TypePtr declared = lower_type(*var_type)) {
                        folded->type = declared;
                    }
                }
                current_scope_ = saved_scope;
                if (folded) return folded;
                if (init->kind == NodeKind::IntegerLit) {
                    auto out = make_node(IrKind::IntConst, n);
                    out->int_value = init->int_value;
                    out->type = module_->types.int_t(32, true);
                    return out;
                }
                if (init->kind == NodeKind::BoolLit) {
                    auto out = make_node(IrKind::BoolConst, n);
                    out->bool_value =
                        (init->keyword_id == KeywordId::True);
                    out->type = module_->types.bool_t();
                    return out;
                }
                if (init->kind == NodeKind::FloatLit) {
                    auto out = make_node(IrKind::FloatConst, n);
                    out->float_value = init->float_value;
                    out->type = module_->types.float_t(64);
                    return out;
                }
            }
        }
        // Namespace-scope variable — `std::cout`, `std::cerr`, user
        // globals. Emit a `GlobalRef` lvalue typed as the global's
        // declared type.
        if (d->kind == DeclKind::Variable) {
            if (auto it = global_var_map_.find(d);
                it != global_var_map_.end()) {
                auto out = make_node(IrKind::GlobalRef, n);
                out->global_ref = it->second;
                out->type = it->second->type;
                return out;
            }
            // Constexpr Variable with a literal init handled above.
            // Any other Variable kind falls through to the placeholder.
        }
        // Function name in expression position via QualifiedName —
        // `&std::foo` / `auto fp = std::foo;`. Same function-to-pointer
        // decay as the NameRef path, just reached through QualifiedName.
        if (d->kind == DeclKind::Function && d->ast_node) {
            auto it = fn_ast_to_ir_.find(d->ast_node);
            if (it != fn_ast_to_ir_.end()) {
                Function* target = it->second;
                auto out = make_node(IrKind::FuncAddr, n);
                out->callee = target;
                std::vector<TypePtr> param_types;
                param_types.reserve(target->params.size());
                for (const auto& pv : target->params) {
                    if (pv) param_types.push_back(pv->type);
                }
                TypePtr fn_t = module_->types.function_of(
                    target->return_type, std::move(param_types));
                out->type = module_->types.pointer_to(fn_t);
                return out;
            }
        }
        // Future kinds (Type-via-conversion) plug in here. For now,
        // fall back to a placeholder so the failure is loud and
        // obviously not-an-enum.
        return placeholder(n, "qualified-name expression: unsupported decl kind");
    }

    // Build a FieldAccess chain `Deref(this)`.f[path[0]].f[path[1]]…
    // navigating nested base subobjects to reach the targeted field.
    IrNodePtr synthesize_this_field_access(const Node& src,
                                           const std::vector<std::size_t>& path) {
        auto this_ref = make_node(IrKind::VarRef, src);
        this_ref->var_ref = this_var_;
        this_ref->type = this_var_->type;

        auto deref = make_node(IrKind::UnaryOp, src);
        deref->un_op = UnOp::Deref;
        deref->type = module_->types.struct_of(current_class_);
        deref->children.push_back(std::move(this_ref));

        return build_field_chain(std::move(deref), current_class_,
                                 path, /*subobj_mode_after_first=*/true, src);
    }

    // Walk `path` from `obj` (a struct lvalue of class `cls`), wrapping
    // each step in a FieldAccess. `subobj_after_first` flips the layout
    // we index into after the first step — the entry-level uses
    // complete layout (vbases + nv); subsequent steps use the nested
    // subobject's nv_fields, matching the storage shape that the
    // subobject Values were built with.
    IrNodePtr build_field_chain(IrNodePtr obj, Class* cls,
                                const std::vector<std::size_t>& path,
                                bool /*unused*/,
                                const Node& src) {
        for (std::size_t step = 0; step < path.size(); ++step) {
            if (!cls) break;
            const std::size_t idx = path[step];
            if (idx >= cls->fields.size()) break;
            TypePtr step_type = cls->fields[idx].type;
            auto fa = make_node(IrKind::FieldAccess, src);
            fa->class_ref = cls;
            fa->field_index = static_cast<std::uint32_t>(idx);
            fa->type = step_type;
            fa->children.push_back(std::move(obj));
            obj = std::move(fa);
            cls = (step_type
                    && step_type->kind == TypeKind::Struct)
                       ? step_type->class_def
                       : nullptr;
        }
        return obj;
    }

    // Build a `Call` to `target` for the operator-overload form of a
    // BinaryOp. Member operators consume LHS as `this` and RHS as the
    // single parameter; free operators take both sides as call args.
    // Each arg is bound according to the param's static type — by
    // value via `to_rvalue` for non-reference params, or via
    // `bind_ref` for `T&` / `const T&` params.
    IrNodePtr lower_overloaded_bin_op(const Node& n, Function* target) {
        if (!target) return nullptr;
        if (target->owning_class) {
            IrNodePtr obj_ir = lower_expr(*n.children[0]);
            if (!obj_ir) return nullptr;
            obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);
            TypePtr this_t = module_->types.pointer_to(
                module_->types.struct_of(target->owning_class));
            auto addr = make_node(IrKind::UnaryOp, n);
            addr->un_op = UnOp::AddrOf;
            addr->type = this_t;
            addr->children.push_back(std::move(obj_ir));

            auto call = make_node(IrKind::Call, n);
            call->callee = target;
            call->type = target->return_type;
            call->children.push_back(std::move(addr));

            // The synth `operator<` style takes one explicit parameter
            // (the RHS). The implicit `this` already sits at param 0,
            // so the explicit RHS binds to param index 1.
            IrNodePtr rhs_ir = lower_expr(*n.children[1]);
            if (target->params.size() >= 2
                && target->params[1]->type
                && target->params[1]->type->kind == TypeKind::Reference) {
                rhs_ir = bind_ref(std::move(rhs_ir),
                                   target->params[1]->type, *n.children[1]);
            } else {
                rhs_ir = to_rvalue(std::move(rhs_ir));
            }
            call->children.push_back(std::move(rhs_ir));
            return call;
        }
        // Free operator: both operands as call args.
        auto call = make_node(IrKind::Call, n);
        call->callee = target;
        call->type = target->return_type;
        for (std::size_t i = 0; i < 2; ++i) {
            IrNodePtr arg = lower_expr(*n.children[i]);
            if (i < target->params.size()
                && target->params[i]->type
                && target->params[i]->type->kind == TypeKind::Reference) {
                arg = bind_ref(std::move(arg),
                                target->params[i]->type, *n.children[i]);
            } else {
                arg = to_rvalue(std::move(arg));
            }
            call->children.push_back(std::move(arg));
        }
        return call;
    }

    IrNodePtr lower_binary_op(const Node& n) {
        if (n.children.size() < 2) return placeholder(n, "binary-op missing parts");
        // Overload-resolved class operator (e.g. defaulted `<=>` derives
        // `<` / `==` / …): route through a regular `Call` to the picked
        // function. Member operators take `this` from the LHS; free
        // operators consume both sides as call args.
        Function* target = nullptr;
        // Unresolved-decl fallback (CB-73): when `resolve_operator`
        // didn't pin `n.resolved_decl` — typical when LHS is a
        // class-template instance whose primary's member operator
        // has a template-dependent parameter type
        // (`typename C::value_type`), and `pick_best` couldn't rank
        // the dependent param against a concrete RHS — try a
        // direct member-operator lookup on the LHS's instance IR
        // Class via `find_method`. Restricted to overloadable
        // binary operators where the receiver naturally provides
        // `this` (compound-assign, comparison, plain `=`, plain
        // arithmetic on class lhs). The arity-1 form (LHS as
        // `this`, RHS as explicit arg) keeps find_method's
        // overload disambiguation aligned with the member's
        // signature.
        if (!n.resolved_decl) {
            std::string_view op_name;
            switch (n.punct_id) {
                case PunctuatorId::Assign:        op_name = "operator="; break;
                case PunctuatorId::PlusAssign:    op_name = "operator+="; break;
                case PunctuatorId::MinusAssign:   op_name = "operator-="; break;
                case PunctuatorId::StarAssign:    op_name = "operator*="; break;
                case PunctuatorId::SlashAssign:   op_name = "operator/="; break;
                case PunctuatorId::PercentAssign: op_name = "operator%="; break;
                case PunctuatorId::AmpAssign:     op_name = "operator&="; break;
                case PunctuatorId::PipeAssign:    op_name = "operator|="; break;
                case PunctuatorId::CaretAssign:   op_name = "operator^="; break;
                case PunctuatorId::LeftShiftAssign:
                                                  op_name = "operator<<="; break;
                case PunctuatorId::RightShiftAssign:
                                                  op_name = "operator>>="; break;
                default: break;
            }
            if (!op_name.empty()) {
                Class* recv_cls = nullptr;
                NodePtr recv_t = infer_type(*n.children[0], st_,
                                              current_scope_);
                // Detect the CB-76 shape: the LHS is a class-typed
                // method call / operator chain whose AST `resolved_decl`
                // points at the primary template. infer_type returns
                // the primary's return-type spelling (the injected
                // class name as a bare NameRef), which lower_type
                // can't resolve because that primary class has no
                // concrete IR Class. Recognise it as
                // `Reference(NameRef-or-QualifiedName)` with no
                // resolved_decl chain into the instance, and fall back
                // to lowering the LHS as IR (which honors its own
                // chain — `operator*` returns a Reference whose
                // pointee is the receiver's concrete IR class). The
                // narrow gate avoids double-lowering for plain LHSes
                // (primitive `int = int`, simple member access) that
                // would also emit the LHS's diagnostics twice.
                bool template_chain_shape = false;
                if (recv_t) {
                    const Node* probe = recv_t.get();
                    while (probe
                           && (probe->kind == NodeKind::ReferenceType
                                || probe->kind == NodeKind::QualifiedType)) {
                        if (probe->children.empty()
                            || !probe->children[0]) {
                            probe = nullptr;
                            break;
                        }
                        probe = probe->children[0].get();
                    }
                    if (probe) {
                        TypePtr recv_irt = lower_type(*probe);
                        recv_cls = (recv_irt
                            && recv_irt->kind == TypeKind::Struct)
                                ? recv_irt->class_def : nullptr;
                        if (!recv_cls
                            && recv_t->kind == NodeKind::ReferenceType
                            && (probe->kind == NodeKind::NameRef
                                 || probe->kind == NodeKind::QualifiedName
                                 || probe->kind == NodeKind::TemplateId)) {
                            template_chain_shape = true;
                        }
                    }
                }
                if (!recv_cls && template_chain_shape) {
                    IrNodePtr lhs_ir = lower_expr(*n.children[0]);
                    if (lhs_ir && lhs_ir->type) {
                        TypePtr lhs_t = lhs_ir->type;
                        while (lhs_t
                               && (lhs_t->kind == TypeKind::Reference
                                    || lhs_t->kind == TypeKind::Pointer)) {
                            lhs_t = lhs_t->pointee;
                        }
                        if (lhs_t
                            && lhs_t->kind == TypeKind::Struct
                            && lhs_t->class_def) {
                            recv_cls = lhs_t->class_def;
                        }
                    }
                }
                // CB-76 follow-on: infer_type can return null for an
                // LHS that's a member-operator chain whose own
                // resolved_decl hasn't been pinned (`*it` where the
                // UnaryOp's operator* dispatch happens at lower time
                // via the `find_method` fallback). Restricted to
                // UnaryOp / CallExpr shapes — these are
                // operator-resolution chains whose return type IS a
                // class reference; primitive field access via
                // MemberAccess (`d.x` on a diamond-ambiguous member)
                // would also pass `recv_t == null` but lowering the
                // LHS twice prints the field-access diagnostic
                // twice. Lower the LHS speculatively and peel its
                // IR type's Reference / Pointer to recover the
                // class.
                if (!recv_cls) {
                    const Node& lhs_ast = *n.children[0];
                    const bool chain_shape =
                        lhs_ast.kind == NodeKind::UnaryOp
                        || lhs_ast.kind == NodeKind::CallExpr;
                    if (chain_shape) {
                        IrNodePtr probe_lhs = lower_expr(lhs_ast);
                        if (probe_lhs && probe_lhs->type) {
                            TypePtr lhs_t = probe_lhs->type;
                            while (lhs_t
                                   && (lhs_t->kind == TypeKind::Reference
                                        || lhs_t->kind == TypeKind::Pointer)) {
                                lhs_t = lhs_t->pointee;
                            }
                            if (lhs_t
                                && lhs_t->kind == TypeKind::Struct
                                && lhs_t->class_def) {
                                recv_cls = lhs_t->class_def;
                            }
                        }
                    }
                }
                if (recv_cls) {
                    bool ambig = false;
                    target = find_method(recv_cls, op_name, ambig,
                                          /*recv_is_const=*/false,
                                          /*call_arg_count=*/1);
                    // Lvalue-vs-rvalue tie-break for assignment-class
                    // operators that overload on `const T&` and
                    // `T&&` (the canonical output-iterator shape —
                    // `back_insert_iterator::operator=(const __vt&)`
                    // + `operator=(__vt&&)`). `find_method` flags the
                    // pair as ambiguous because no argument-type
                    // match runs there; cpplet's IR doesn't model
                    // rvalue-vs-lvalue references separately either,
                    // so the tie-break runs at the AST level: walk
                    // the class's matching-name methods and pick the
                    // one whose ParamDecl's first param type is a
                    // `ReferenceType` with `punct_id == Amp` (lvalue
                    // ref), skipping `LogicalAnd` (rvalue ref). The
                    // RHS being an lvalue makes the lvalue-ref
                    // overload the one ordinary overload resolution
                    // would pick.
                    if (!target && ambig) {
                        for (Function* m : recv_cls->methods) {
                            if (!m || m->name != op_name) continue;
                            if (m->owning_class != recv_cls) continue;
                            if (!m->ast_back) continue;
                            const Node& fn_ast = *m->ast_back;
                            if (fn_ast.children.size() < 3) continue;
                            const Node& pl = *fn_ast.children[2];
                            if (pl.kind != NodeKind::ParamList) continue;
                            // First user-visible ParamDecl.
                            const Node* first_pd = nullptr;
                            for (const auto& c : pl.children) {
                                if (c && c->kind == NodeKind::ParamDecl) {
                                    first_pd = c.get();
                                    break;
                                }
                            }
                            if (!first_pd || first_pd->children.empty()) continue;
                            const Node* pt = first_pd->children[0].get();
                            // Peel QualifiedType (const).
                            while (pt && pt->kind == NodeKind::QualifiedType
                                   && !pt->children.empty()) {
                                pt = pt->children[0].get();
                            }
                            // Lvalue-ref preferred over rvalue-ref.
                            if (pt && pt->kind == NodeKind::ReferenceType
                                && pt->punct_id == PunctuatorId::Amp) {
                                target = m;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (n.resolved_decl && n.resolved_decl->ast_node) {
            auto it = fn_ast_to_ir_.find(n.resolved_decl->ast_node);
            if (it != fn_ast_to_ir_.end()) {
                target = it->second;
            } else if (n.resolved_decl->owning_scope
                       && n.resolved_decl->owning_scope->kind
                            == ScopeKind::Class) {
                // Picker pinned the primary template's member
                // operator overload (e.g. `vector<T,A>::operator=`);
                // the lowerer holds the instance's method under a
                // different ast_node. Find it via the LHS receiver's
                // instance class. CB-40.
                NodePtr recv_t = infer_type(*n.children[0], st_,
                                              current_scope_);
                Class* recv_cls = nullptr;
                if (recv_t) {
                    const Node* probe = recv_t.get();
                    while (probe
                           && (probe->kind == NodeKind::ReferenceType
                                || probe->kind == NodeKind::QualifiedType)) {
                        if (probe->children.empty() || !probe->children[0]) {
                            probe = nullptr;
                            break;
                        }
                        probe = probe->children[0].get();
                    }
                    if (probe) {
                        TypePtr recv_irt = lower_type(*probe);
                        recv_cls = (recv_irt
                            && recv_irt->kind == TypeKind::Struct)
                                ? recv_irt->class_def : nullptr;
                    }
                }
                // CB-76 follow-on: `infer_type` may return a
                // ReferenceType wrapping a bare NameRef for the
                // primary template (e.g.
                // `back_insert_iterator&` from the primary
                // `operator*()` return spelling), which
                // `lower_type` cannot resolve to a concrete IR
                // Class — the primary doesn't have one. Recover by
                // speculatively lowering the LHS as IR (the
                // operator-call chain produces a Reference whose
                // pointee IS the concrete instance class). Same
                // shape gate as the `!n.resolved_decl` fallback —
                // UnaryOp / CallExpr only, so plain `x = y` or
                // `arr[i] = y` paths don't lower the LHS twice.
                if (!recv_cls) {
                    const Node& lhs_ast = *n.children[0];
                    const bool chain_shape =
                        lhs_ast.kind == NodeKind::UnaryOp
                        || lhs_ast.kind == NodeKind::CallExpr;
                    if (chain_shape) {
                        IrNodePtr probe_lhs = lower_expr(lhs_ast);
                        if (probe_lhs && probe_lhs->type) {
                            TypePtr lhs_t = probe_lhs->type;
                            while (lhs_t
                                   && (lhs_t->kind == TypeKind::Reference
                                        || lhs_t->kind == TypeKind::Pointer)) {
                                lhs_t = lhs_t->pointee;
                            }
                            if (lhs_t
                                && lhs_t->kind == TypeKind::Struct
                                && lhs_t->class_def) {
                                recv_cls = lhs_t->class_def;
                            }
                        }
                    }
                }
                {
                    if (recv_cls) {
                            std::string_view m_name =
                                n.resolved_decl->name;
                            bool ambig = false;
                            int call_arg_count =
                                static_cast<int>(n.children.size()) - 1;
                            target = find_method(recv_cls, m_name, ambig,
                                                  /*recv_is_const=*/false,
                                                  call_arg_count);
                            if (!target && ambig
                                && n.resolved_decl->ast_node) {
                                // Disambiguate by primary's chosen
                                // first user-param shape (lvalue vs
                                // rvalue ref, const-vs-non, plain
                                // vs templated). Each candidate
                                // method's `ast_back` is the
                                // instantiator's clone — its first
                                // user-param's ReferenceType punct_id
                                // and child shape mirror the primary.
                                const Node* primary_pl = nullptr;
                                const Node& pdn = *n.resolved_decl->ast_node;
                                if ((pdn.kind == NodeKind::FuncDef
                                      || pdn.kind == NodeKind::FuncDecl)
                                    && pdn.children.size() >= 3
                                    && pdn.children[2]
                                    && pdn.children[2]->kind == NodeKind::ParamList) {
                                    primary_pl = pdn.children[2].get();
                                }
                                const Node* primary_p0 = nullptr;
                                if (primary_pl) {
                                    for (const auto& pd : primary_pl->children) {
                                        if (pd && pd->kind == NodeKind::ParamDecl) {
                                            if (!pd->children.empty()) {
                                                primary_p0 = pd->children[0].get();
                                            }
                                            break;
                                        }
                                    }
                                }
                                auto ref_kind = [](const Node* t) -> int {
                                    if (!t) return -1;
                                    if (t->kind != NodeKind::ReferenceType) return 0;
                                    return (t->punct_id == PunctuatorId::LogicalAnd) ? 2 : 1;
                                };
                                auto param_under_ref =
                                    [](const Node* t) -> const Node* {
                                    if (!t) return nullptr;
                                    if (t->kind != NodeKind::ReferenceType) return t;
                                    return t->children.empty() ? nullptr
                                                                : t->children[0].get();
                                };
                                auto is_const_qual = [](const Node* t) -> bool {
                                    return t
                                        && t->kind == NodeKind::QualifiedType
                                        && t->keyword_id == KeywordId::Const;
                                };
                                const int primary_rk = ref_kind(primary_p0);
                                const Node* primary_under = param_under_ref(primary_p0);
                                const bool primary_const = is_const_qual(primary_under);
                                for (Function* m : recv_cls->methods) {
                                    if (m->name != m_name) continue;
                                    if (m->owning_class != recv_cls) continue;
                                    if (!m->ast_back) continue;
                                    const Node& mn = *m->ast_back;
                                    if (mn.children.size() < 3
                                        || !mn.children[2]
                                        || mn.children[2]->kind != NodeKind::ParamList)
                                        continue;
                                    const Node* cand_p0 = nullptr;
                                    for (const auto& pd : mn.children[2]->children) {
                                        if (pd && pd->kind == NodeKind::ParamDecl) {
                                            if (!pd->children.empty()) {
                                                cand_p0 = pd->children[0].get();
                                            }
                                            break;
                                        }
                                    }
                                    if (ref_kind(cand_p0) != primary_rk) continue;
                                    const Node* cand_under = param_under_ref(cand_p0);
                                    if (is_const_qual(cand_under) != primary_const)
                                        continue;
                                    target = m;
                                    break;
                                }
                            }
                        }
                    }
            }
        }
        if (target) {
            if (auto call = lower_overloaded_bin_op(n, target)) {
                // C++20 [over.match.oper]/9 rewritten candidate:
                // `a != b` with no viable `operator!=` but a
                // viable `operator==` lowers as `!(a == b)`. The
                // resolver pinned the `==` function and set
                // `is_rewritten_eq`; we wrap the call here.
                if (n.is_rewritten_eq) {
                    auto not_node = make_node(IrKind::UnaryOp, n);
                    not_node->un_op = UnOp::LogicalNot;
                    not_node->type = module_->types.bool_t();
                    not_node->children.push_back(std::move(call));
                    return not_node;
                }
                return call;
            }
        }
        if (n.punct_id == PunctuatorId::Assign) {
            // Special case: `*p = T(args...)` where T is a class
            // type with a user-declared ctor matching the arg
            // count. Substitute lowering of the assignment with a
            // direct ctor call `T::T(p, args...)` so the user-
            // declared ctor body fires (with its side-effects and
            // mem-init list). Used by
            // `allocator_traits::construct<T,Args...>` whose body
            // is exactly `*p = T(args...)` — without this special
            // case the RHS routes through `lower_class_construct`,
            // which builds an aggregate-init Construct value and
            // skips user-defined initialisation logic.
            const Node& lhs = *n.children[0];
            const Node& rhs = *n.children[1];
            if (lhs.kind == NodeKind::UnaryOp
                && lhs.punct_id == PunctuatorId::Star
                && lhs.children.size() == 1
                && rhs.kind == NodeKind::CallExpr
                && rhs.children.size() == 2
                && rhs.children[0]
                && rhs.children[1]
                && rhs.children[1]->kind == NodeKind::ArgList) {
                TypePtr cls_type = lower_type(*rhs.children[0]);
                if (cls_type
                    && cls_type->kind == TypeKind::Struct
                    && cls_type->class_def) {
                    const Node& args = *rhs.children[1];
                    // Lower args up-front so we can both type-rank
                    // ctor candidates (`build_class_ctor_call_block`-
                    // style) and detect the copy-from-same-class
                    // shape that has no user-declared ctor.
                    std::vector<IrNodePtr> arg_irs;
                    std::vector<TypePtr>   arg_types;
                    bool args_ok = true;
                    for (const auto& a : args.children) {
                        if (!a) continue;
                        IrNodePtr ir = lower_expr(*a);
                        if (!ir) { args_ok = false; break; }
                        arg_types.push_back(ir->type);
                        arg_irs.push_back(std::move(ir));
                    }
                    if (args_ok) {
                        Function* ctor =
                            pick_constructor(cls_type->class_def, arg_types);
                        if (ctor) {
                            IrNodePtr ptr =
                                to_rvalue(lower_expr(*lhs.children[0]));
                            if (ptr) {
                                auto call = make_node(IrKind::Call, n);
                                call->callee = ctor;
                                call->type = ctor->return_type;
                                call->children.push_back(std::move(ptr));
                                for (std::size_t i = 0;
                                      i < arg_irs.size(); ++i) {
                                    TypePtr ref_type = nullptr;
                                    const std::size_t pidx = i + 1;
                                    if (pidx < ctor->params.size()) {
                                        const Variable* pv =
                                            ctor->params[pidx].get();
                                        if (pv && pv->type
                                            && pv->type->kind
                                                == TypeKind::Reference) {
                                            ref_type = pv->type;
                                        }
                                    }
                                    if (ref_type) {
                                        call->children.push_back(
                                            bind_ref(std::move(arg_irs[i]),
                                                      ref_type, n));
                                    } else {
                                        call->children.push_back(
                                            to_rvalue(std::move(arg_irs[i])));
                                    }
                                }
                                return call;
                            }
                        }
                        // Implicit-copy fallback: `*p = T(arg)` with
                        // a single arg of the SAME class type and no
                        // user-declared ctor that matches — emit a
                        // plain assign `*p = arg`. Mirrors the
                        // implicit copy-assignment that the language
                        // would synthesise; required for
                        // `allocator_traits::construct<P, P>` whose
                        // body is `*p = T(args...)` where the lone
                        // `args_0` is itself a `P` (the migration-
                        // copy path in `vector::_grow_storage` for
                        // class-typed elements).
                        // Peel one level of Reference on the arg's
                        // type — for `args_0: const P&` the param's
                        // VarRef carries `Reference(Struct P)`, and
                        // we want the underlying `Struct P` for the
                        // same-class match.
                        TypePtr arg_underlying =
                            (!arg_types.empty() && arg_types[0]
                              && arg_types[0]->kind == TypeKind::Reference)
                            ? arg_types[0]->pointee
                            : (arg_types.empty() ? nullptr : arg_types[0]);
                        if (arg_irs.size() == 1
                            && arg_underlying
                            && arg_underlying->kind == TypeKind::Struct
                            && arg_underlying->class_def
                                == cls_type->class_def) {
                            IrNodePtr ptr_lv =
                                lower_expr(*lhs.children[0]);
                            if (ptr_lv) {
                                auto deref = make_node(IrKind::UnaryOp, n);
                                deref->un_op = UnOp::Deref;
                                deref->type = cls_type;
                                deref->children.push_back(
                                    to_rvalue(std::move(ptr_lv)));
                                auto assign = make_node(IrKind::Assign, n);
                                assign->type = cls_type;
                                assign->children.push_back(std::move(deref));
                                assign->children.push_back(
                                    to_rvalue(std::move(arg_irs[0])));
                                return assign;
                            }
                        }
                    }
                }
            }
            auto out = make_node(IrKind::Assign, n);
            out->children.push_back(lower_expr(*n.children[0]));
            IrNodePtr rhs_rv = to_rvalue(lower_expr(*n.children[1]));
            // Bool ↔ Int integral promotion at the assign site
            // ([conv.prom]/6). CB-37: without the wrap, `int x; bool
            // b = true; x = b;` would shove the Bool payload into
            // x's Int slot and `return x;` would read 0.
            if (out->children[0] && out->children[0]->type) {
                rhs_rv = promote_integral_if_needed(
                    out->children[0]->type, std::move(rhs_rv), n);
            }
            out->children.push_back(std::move(rhs_rv));
            if (out->children[0]) out->type = out->children[0]->type;
            return out;
        }
        // Compound assignment: `a OP= b` lowers as `a = a OP b`. The
        // `a` subexpression is evaluated twice in the IR — fine for
        // V1 since cpplet's tree-interp re-walks lvalue chains
        // cheaply and there's no observable side-effect duplication
        // for the canonical NameRef / VarRef / FieldAccess shapes.
        // A future Phase could introduce a dedicated CompoundAssign
        // IR node that evaluates the lvalue once.
        BinOp compound_op = BinOp::Add;
        bool is_compound = false;
        switch (n.punct_id) {
            case PunctuatorId::PlusAssign:        compound_op = BinOp::Add;     is_compound = true; break;
            case PunctuatorId::MinusAssign:       compound_op = BinOp::Sub;     is_compound = true; break;
            case PunctuatorId::StarAssign:        compound_op = BinOp::Mul;     is_compound = true; break;
            case PunctuatorId::SlashAssign:       compound_op = BinOp::Div;     is_compound = true; break;
            case PunctuatorId::PercentAssign:     compound_op = BinOp::Mod;     is_compound = true; break;
            case PunctuatorId::AmpAssign:         compound_op = BinOp::BitAnd;  is_compound = true; break;
            case PunctuatorId::PipeAssign:        compound_op = BinOp::BitOr;   is_compound = true; break;
            case PunctuatorId::CaretAssign:       compound_op = BinOp::BitXor;  is_compound = true; break;
            case PunctuatorId::LeftShiftAssign:   compound_op = BinOp::BitShl;  is_compound = true; break;
            case PunctuatorId::RightShiftAssign:  compound_op = BinOp::BitShr;  is_compound = true; break;
            default: break;
        }
        if (is_compound) {
            auto lhs_lv = lower_expr(*n.children[0]);
            auto lhs_rv = lower_expr(*n.children[0]);
            auto rhs    = to_rvalue(lower_expr(*n.children[1]));
            if (!lhs_lv || !lhs_rv || !rhs) {
                return placeholder(n, "compound-assign: child didn't lower");
            }
            auto op = make_node(IrKind::BinaryOp, n);
            op->bin_op = compound_op;
            op->type = lhs_lv->type;
            op->children.push_back(to_rvalue(std::move(lhs_rv)));
            op->children.push_back(std::move(rhs));
            auto assign = make_node(IrKind::Assign, n);
            assign->type = lhs_lv->type;
            assign->children.push_back(std::move(lhs_lv));
            assign->children.push_back(std::move(op));
            return assign;
        }
        // Built-in three-way comparison `<=>` on primitive operands.
        // The standard says `a <=> b` yields `std::strong_ordering`
        // (or `partial_ordering` for floats). cpplet doesn't model
        // the ordering classes inside the IR — instead we lower as
        // a Ternary chain that yields an int with -1 / 0 / 1, which
        // is what every downstream comparison-with-zero shape
        // (`r < 0`, `r == 0`, `r > 0`) ultimately reads. Class-typed
        // `<=>` operands take the overloaded-operator path above
        // and aren't affected.
        if (n.punct_id == PunctuatorId::Spaceship) {
            auto lhs_lo = lower_expr(*n.children[0]);
            auto rhs_lo = lower_expr(*n.children[1]);
            if (!lhs_lo || !rhs_lo
                || !lhs_lo->type || !rhs_lo->type) {
                return placeholder(n, "spaceship: operand didn't lower");
            }
            const TypeKind lk = lhs_lo->type->kind;
            const TypeKind rk = rhs_lo->type->kind;
            const bool both_arith =
                (lk == TypeKind::Int || lk == TypeKind::Bool
                 || lk == TypeKind::Float)
                && (rk == TypeKind::Int || rk == TypeKind::Bool
                    || rk == TypeKind::Float);
            const bool both_ptr =
                lk == TypeKind::Pointer && rk == TypeKind::Pointer;
            if (both_arith || both_ptr) {
                TypePtr int_t = module_->types.int_t(32, true);
                // Materialize lhs / rhs into vars so we can read
                // each side twice without re-running side effects.
                auto lhs_rv = to_rvalue(std::move(lhs_lo));
                auto rhs_rv = to_rvalue(std::move(rhs_lo));
                std::function<IrNodePtr(const IrNode&)> mk_clone =
                    [&](const IrNode& src) -> IrNodePtr {
                    auto c = make_node(src.kind, n);
                    c->type = src.type;
                    c->int_value = src.int_value;
                    c->bool_value = src.bool_value;
                    c->float_value = src.float_value;
                    c->callee = src.callee;
                    c->class_ref = src.class_ref;
                    c->var_ref = src.var_ref;
                    c->global_ref = src.global_ref;
                    c->bin_op = src.bin_op;
                    c->un_op = src.un_op;
                    c->field_index = src.field_index;
                    for (const auto& ch : src.children) {
                        c->children.push_back(
                            ch ? mk_clone(*ch) : IrNodePtr{});
                    }
                    return c;
                };
                auto cmp = [&](BinOp opb) {
                    auto cmp_n = make_node(IrKind::BinaryOp, n);
                    cmp_n->bin_op = opb;
                    cmp_n->type = module_->types.bool_t();
                    cmp_n->children.push_back(mk_clone(*lhs_rv));
                    cmp_n->children.push_back(mk_clone(*rhs_rv));
                    return cmp_n;
                };
                auto neg_one = make_node(IrKind::IntConst, n);
                neg_one->type = int_t;
                neg_one->int_value = -1;
                auto pos_one = make_node(IrKind::IntConst, n);
                pos_one->type = int_t;
                pos_one->int_value = 1;
                auto zero = make_node(IrKind::IntConst, n);
                zero->type = int_t;
                zero->int_value = 0;
                auto inner = make_node(IrKind::Ternary, n);
                inner->type = int_t;
                inner->children.push_back(cmp(BinOp::Gt));
                inner->children.push_back(std::move(pos_one));
                inner->children.push_back(std::move(zero));
                auto outer = make_node(IrKind::Ternary, n);
                outer->type = int_t;
                outer->children.push_back(cmp(BinOp::Lt));
                outer->children.push_back(std::move(neg_one));
                outer->children.push_back(std::move(inner));
                return outer;
            }
            return placeholder(n, "spaceship: non-arith operands");
        }
        BinOp op;
        if (!map_bin_op(n.punct_id, op)) {
            return placeholder(n, "binary-op operator not yet lowered");
        }
        auto out = make_node(IrKind::BinaryOp, n);
        out->bin_op = op;
        out->children.push_back(to_rvalue(lower_expr(*n.children[0])));
        out->children.push_back(to_rvalue(lower_expr(*n.children[1])));
        const TypePtr lt = out->children[0] ? out->children[0]->type : nullptr;
        const TypePtr rt = out->children[1] ? out->children[1]->type : nullptr;
        const bool l_ptr = lt && lt->kind == TypeKind::Pointer;
        const bool r_ptr = rt && rt->kind == TypeKind::Pointer;
        switch (op) {
            case BinOp::Lt: case BinOp::Le: case BinOp::Gt: case BinOp::Ge:
            case BinOp::Eq: case BinOp::Ne:
            case BinOp::LogicalAnd: case BinOp::LogicalOr:
                out->type = module_->types.bool_t();
                break;
            case BinOp::Add:
                // `p + i` or `i + p` → pointer; otherwise lhs type.
                out->type = l_ptr ? lt : (r_ptr ? rt : lt);
                break;
            case BinOp::Sub:
                // `p - i` → pointer; `p - q` → ptrdiff (int).
                if (l_ptr && r_ptr) {
                    out->type = module_->types.int_t(32, true);
                } else {
                    out->type = lt;
                }
                break;
            default:
                out->type = lt;
                break;
        }
        return out;
    }

    IrNodePtr lower_unary_op(const Node& n) {
        if (n.children.empty()) return placeholder(n, "unary-op missing operand");
        // Overload-resolved class operator (e.g. iterator's
        // `operator*` / `operator++` / `operator++(int)`): route
        // through a regular `Call` to the picked function. For a
        // member operator: take `this` from the operand. For a free
        // operator: pass the operand as the call's first arg.
        Function* target = nullptr;
        // Unresolved-decl fallback (CB-71): when `resolve_operator`
        // didn't pin `n.resolved_decl` — typical when the operand
        // is a using-alias to a class-template instance (e.g.
        // `chrono::seconds`, an alias for `duration<int64_t>`) and
        // `try_member_operator`'s class-path lookup landed on the
        // alias Decl instead of the underlying class — try a
        // direct member-operator lookup on the operand's instance
        // IR Class via `find_method`. Restricted to the unary
        // overloadable operators (`++ -- * + - ~ !`) so primitive
        // built-in unary ops on int/bool/etc. don't pay for an
        // unnecessary class probe.
        if (!n.resolved_decl) {
            std::string_view op_name;
            switch (n.punct_id) {
                case PunctuatorId::PlusPlus:   op_name = "operator++"; break;
                case PunctuatorId::MinusMinus: op_name = "operator--"; break;
                case PunctuatorId::Star:       op_name = "operator*"; break;
                case PunctuatorId::Plus:       op_name = "operator+"; break;
                case PunctuatorId::Minus:      op_name = "operator-"; break;
                case PunctuatorId::Tilde:      op_name = "operator~"; break;
                case PunctuatorId::LogicalNot: op_name = "operator!"; break;
                default: break;
            }
            if (!op_name.empty()) {
                NodePtr recv_t = infer_type(*n.children[0], st_,
                                              current_scope_);
                if (recv_t) {
                    const Node* probe = recv_t.get();
                    while (probe
                           && (probe->kind == NodeKind::ReferenceType
                                || probe->kind == NodeKind::QualifiedType)) {
                        if (probe->children.empty()
                            || !probe->children[0]) {
                            probe = nullptr;
                            break;
                        }
                        probe = probe->children[0].get();
                    }
                    if (probe) {
                        TypePtr recv_irt = lower_type(*probe);
                        Class* recv_cls = (recv_irt
                            && recv_irt->kind == TypeKind::Struct)
                                ? recv_irt->class_def : nullptr;
                        if (recv_cls) {
                            bool ambig = false;
                            target = find_method(recv_cls, op_name, ambig,
                                                  /*recv_is_const=*/false,
                                                  /*call_arg_count=*/0);
                        }
                    }
                }
            }
        }
        if (n.resolved_decl && n.resolved_decl->ast_node) {
            auto it = fn_ast_to_ir_.find(n.resolved_decl->ast_node);
            if (it != fn_ast_to_ir_.end()) {
                target = it->second;
            } else if (n.resolved_decl->owning_scope
                       && n.resolved_decl->owning_scope->kind
                            == ScopeKind::Class) {
                // Picker pinned the primary template's member
                // operator (e.g. `back_insert_iterator<C>::operator*`);
                // the lowerer holds the instance's method under a
                // different ast_node. Mirror lower_binary_op's CB-40
                // recovery for the unary case — look up the method
                // on the operand's instance class via `find_method`.
                NodePtr recv_t = infer_type(*n.children[0], st_,
                                              current_scope_);
                if (recv_t) {
                    const Node* probe = recv_t.get();
                    while (probe
                           && (probe->kind == NodeKind::ReferenceType
                                || probe->kind == NodeKind::QualifiedType)) {
                        if (probe->children.empty() || !probe->children[0]) {
                            probe = nullptr;
                            break;
                        }
                        probe = probe->children[0].get();
                    }
                    if (probe) {
                        TypePtr recv_irt = lower_type(*probe);
                        Class* recv_cls = (recv_irt
                            && recv_irt->kind == TypeKind::Struct)
                                ? recv_irt->class_def : nullptr;
                        if (recv_cls) {
                            std::string_view m_name =
                                n.resolved_decl->name;
                            bool ambig = false;
                            // Unary member operator: arity is 0
                            // (PostfixUnaryOp's dummy `int` param is
                            // synthetic — the IR call passes just
                            // `this`).
                            target = find_method(recv_cls, m_name, ambig,
                                                  /*recv_is_const=*/false,
                                                  /*call_arg_count=*/0);
                        }
                    }
                }
            }
        }
        if (target) {
            if (target->owning_class) {
                // Member call: `this` is &operand.
                IrNodePtr obj_ir = lower_expr(*n.children[0]);
                obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);
                auto addr = make_node(IrKind::UnaryOp, n);
                addr->un_op = UnOp::AddrOf;
                addr->type = module_->types.pointer_to(
                    module_->types.struct_of(target->owning_class));
                addr->children.push_back(std::move(obj_ir));
                auto call = make_node(IrKind::Call, n);
                call->callee = target;
                call->type = target->return_type;
                call->children.push_back(std::move(addr));
                // PostfixUnaryOp's dummy `int` param doesn't get
                // emitted — the call site supplies just `this`.
                return call;
            }
            // Free operator: pass operand as the first arg.
            auto call = make_node(IrKind::Call, n);
            call->callee = target;
            call->type = target->return_type;
            call->children.push_back(
                to_rvalue(lower_expr(*n.children[0])));
            return call;
        }
        UnOp op;
        if (!map_un_op(n.punct_id, n.kind == NodeKind::PostfixUnaryOp, op)) {
            return placeholder(n, "unary-op operator not yet lowered");
        }
        auto out = make_node(IrKind::UnaryOp, n);
        out->un_op = op;
        const bool needs_lvalue = (op == UnOp::PreInc || op == UnOp::PreDec
                                    || op == UnOp::PostInc || op == UnOp::PostDec
                                    || op == UnOp::AddrOf);
        IrNodePtr operand = lower_expr(*n.children[0]);
        // `&f` where `f` is a free function: lower_name_ref already
        // emitted a FuncAddr (function-to-pointer decay). The
        // FuncAddr IS the pointer — no real address-of needed.
        if (op == UnOp::AddrOf && operand && operand->kind == IrKind::FuncAddr) {
            return operand;
        }
        // `&` applied to a Reference-typed value: a reference value
        // already carries a pointer to its referent (bind_ref's
        // AddrOf shape with `type == Reference`). The address-of
        // operator's semantics are "take address of the referent",
        // which is exactly what the reference value holds — no
        // double-AddrOf needed. Without this, `&static_cast<T&>(x)`
        // would produce `& & x` (double indirection). CB-72 —
        // `__builtin_addressof(static_cast<T&>(u))`.
        if (op == UnOp::AddrOf && operand && operand->type
            && operand->type->kind == TypeKind::Reference
            && operand->type->pointee) {
            // Re-type the inner AddrOf from Reference(T) to
            // Pointer(T) so consumers (Assign / FieldAccess) read
            // the right type slot.
            if (operand->kind == IrKind::UnaryOp
                && operand->un_op == UnOp::AddrOf) {
                operand->type = module_->types.pointer_to(
                    operand->type->pointee);
                return operand;
            }
        }
        if (!needs_lvalue) operand = to_rvalue(std::move(operand));
        if (operand) {
            // AddrOf: result is `pointer-to-operand`. Deref: result
            // is the pointee. Inc/dec keep the operand's type
            // (a pointer stays a pointer; an int stays an int).
            if (op == UnOp::AddrOf && operand->type) {
                out->type = module_->types.pointer_to(operand->type);
            } else if (op == UnOp::Deref && operand->type
                       && (operand->type->kind == TypeKind::Pointer
                            || operand->type->kind == TypeKind::Reference)
                       && operand->type->pointee) {
                out->type = operand->type->pointee;
            } else {
                out->type = operand->type;
            }
        }
        out->children.push_back(std::move(operand));
        return out;
    }

    // Looks up a field in `cls`'s flattened list.
    //
    // The flat field list has one entry per physical subobject's
    // field, so:
    //   - A derived class that *shadows* a base field has two indices
    //     for the same name — one in a base subobject (origin != cls),
    //     one in cls itself. Own wins; bases shadowed.
    //   - A diamond non-virtual inheritance gives two indices for the
    //     same inherited name, both with origin == the shared
    //     ancestor. Two physical subobjects → access ambiguous.
    //   - Linear inheritance has exactly one slot per inherited name.
    //
    // Strategy: if `cls` itself declares the name, take it. Otherwise
    // count inherited slots with that name; >1 → ambiguous.
    // Path through nested base subobjects to reach a named field.
    // The first index keys into `cls->fields` (the complete layout —
    // vbase slots + non-virtual base slots + own fields). Subsequent
    // indices key into the base/vbase slot's own nv_fields layout
    // (subobj mode — vbases of the recursive class are skipped, so
    // diamonds resolve to the single most-derived vbase copy).
    bool find_field(Class* cls, std::string_view name,
                    std::vector<std::size_t>& out_path,
                    bool& out_ambiguous) {
        out_ambiguous = false;
        out_path.clear();
        std::vector<std::vector<std::size_t>> hits;
        find_field_collect(cls, name, /*mode=*/Mode::Complete, {}, hits);
        if (hits.empty()) return false;
        if (hits.size() > 1) { out_ambiguous = true; return false; }
        out_path = std::move(hits.front());
        return true;
    }

    enum class Mode { Complete, Subobj };

    // Compute the path from `start` to its `target` base subobject
    // (direct, transitive, or virtual). Returns false if `target`
    // isn't reachable; sets `ambig` if multiple distinct paths reach
    // it (legal-but-rejected per C++ ambiguity rules). `start == target`
    // yields an empty path.
    bool path_to_subobject(Class* start, Class* target,
                           std::vector<std::size_t>& out_path,
                           bool& ambig) {
        ambig = false;
        out_path.clear();
        if (!start || !target) return false;
        if (start == target) return true;
        std::vector<std::vector<std::size_t>> hits;
        path_to_subobject_collect(start, target, Mode::Complete, {}, hits);
        if (hits.empty()) return false;
        if (hits.size() > 1) { ambig = true; return false; }
        out_path = std::move(hits.front());
        return true;
    }

    void path_to_subobject_collect(Class* cls, Class* target, Mode mode,
                                   std::vector<std::size_t> path_so_far,
                                   std::vector<std::vector<std::size_t>>& hits) {
        if (!cls) return;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (cls->field_origin[i] == cls) continue;
            if (mode == Mode::Subobj && is_vbase_slot(cls, i)) continue;
            Class* sub = cls->field_origin[i];
            auto p = path_so_far;
            p.push_back(i);
            if (sub == target) {
                hits.push_back(std::move(p));
            } else {
                path_to_subobject_collect(sub, target, Mode::Subobj,
                                          std::move(p), hits);
            }
        }
    }

    void find_field_collect(Class* cls, std::string_view name,
                            Mode mode,
                            std::vector<std::size_t> path_so_far,
                            std::vector<std::vector<std::size_t>>& hits) {
        if (!cls) return;
        // We always traverse `cls->fields` (complete layout) — that's
        // also the storage shape `default_subobject_value` builds, so
        // path indices stay valid whether the runtime Value is
        // freestanding or embedded as a subobject. Subobj mode just
        // skips vbase slots: the most-derived enclosing class owns
        // the canonical vbase copy, and recursing through duplicated
        // vbase slots inside a subobject would create spurious
        // ambiguity in diamond patterns.
        const std::size_t hits_at_entry = hits.size();
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (cls->field_origin[i] == cls
                && cls->fields[i].name == name) {
                auto p = path_so_far;
                p.push_back(i);
                hits.push_back(std::move(p));
            }
        }
        if (hits.size() > hits_at_entry) return;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (cls->field_origin[i] == cls) continue;     // own
            if (mode == Mode::Subobj
                && is_vbase_slot(cls, i)) continue;
            Class* sub = nullptr;
            if (cls->fields[i].type
                && cls->fields[i].type->kind == TypeKind::Struct) {
                sub = cls->fields[i].type->class_def;
            }
            if (!sub) continue;
            auto p = path_so_far;
            p.push_back(i);
            find_field_collect(sub, name, Mode::Subobj, std::move(p), hits);
        }
    }

    static bool is_vbase_slot(Class* cls, std::size_t slot_idx) {
        if (!cls || slot_idx >= cls->field_origin.size()) return false;
        Class* origin = cls->field_origin[slot_idx];
        if (!origin || origin == cls) return false;
        for (Class* v : cls->virtual_subobjects) {
            if (v == origin) return true;
        }
        return false;
    }

    // Does the source-level type carried by `decl_ast` (a ParamDecl /
    // VarDecl / FieldDecl) start with a top-level `const`? Peels one
    // ReferenceType layer because `const T&` stores const on the
    // pointee, but the receiver bound through such a reference is
    // const-qualified for overload-resolution purposes.
    static bool decl_ast_type_is_const(const Node& decl_ast) {
        if (decl_ast.children.empty() || !decl_ast.children[0]) return false;
        const Node* ty = decl_ast.children[0].get();
        if (ty->kind == NodeKind::ReferenceType) {
            if (ty->children.empty() || !ty->children[0]) return false;
            ty = ty->children[0].get();
        }
        return ty
            && ty->kind == NodeKind::QualifiedType
            && ty->keyword_id == KeywordId::Const;
    }

    // Pointee-const probe for an AST pointer expression: returns
    // true when the static type of the pointed-to object carries a
    // top-level `const`. Used by the `p->method()` shape to decide
    // whether `*p` resolves to the `T m()` or `T m() const` overload.
    bool ast_pointer_deref_is_const(const Node& ptr_expr) {
        if (ptr_expr.kind == NodeKind::ParenExpr
            && ptr_expr.children.size() == 1
            && ptr_expr.children[0]) {
            return ast_pointer_deref_is_const(*ptr_expr.children[0]);
        }
        if (ptr_expr.kind == NodeKind::ThisExpr) {
            // `this->m()` inside a const method — the implicit
            // `this` is `const T*`, so the pointee is const.
            return current_fn_ && current_fn_->is_const_method;
        }
        if (ptr_expr.kind != NodeKind::NameRef) return false;
        if (!ptr_expr.resolved_decl
            || !ptr_expr.resolved_decl->ast_node) return false;
        const Node& d = *ptr_expr.resolved_decl->ast_node;
        if (d.children.empty() || !d.children[0]) return false;
        const Node* ty = d.children[0].get();
        if (!ty || ty->kind != NodeKind::PointerType) return false;
        if (ty->children.empty() || !ty->children[0]) return false;
        const Node* in = ty->children[0].get();
        return in
            && in->kind == NodeKind::QualifiedType
            && in->keyword_id == KeywordId::Const;
    }

    // Receiver-const probe for the AST-side. The IR strips cv-
    // qualifiers, so we walk the source-level shape to ask "is this
    // expression's static type top-level const?" before picking
    // between the `T foo()` / `T foo() const` overload pair.
    // Conservative: anything we don't recognise yields non-const,
    // which keeps existing call sites picking the same non-const
    // overload they did before this helper landed.
    bool ast_receiver_is_const(const Node& expr) {
        switch (expr.kind) {
            case NodeKind::ParenExpr:
                return expr.children.size() == 1
                    && expr.children[0]
                    && ast_receiver_is_const(*expr.children[0]);
            case NodeKind::ThisExpr:
                return current_fn_ && current_fn_->is_const_method;
            case NodeKind::NameRef:
                if (expr.resolved_decl && expr.resolved_decl->ast_node) {
                    return decl_ast_type_is_const(
                        *expr.resolved_decl->ast_node);
                }
                return false;
            case NodeKind::UnaryOp:
                // `*p` — pointee const-ness comes from the pointer's
                // own declared type (`const T*` → const pointee).
                if (expr.punct_id == PunctuatorId::Star
                    && expr.children.size() == 1
                    && expr.children[0]) {
                    const Node& sub = *expr.children[0];
                    if (sub.kind == NodeKind::NameRef
                        && sub.resolved_decl
                        && sub.resolved_decl->ast_node) {
                        const Node& d = *sub.resolved_decl->ast_node;
                        if (!d.children.empty() && d.children[0]) {
                            const Node* ty = d.children[0].get();
                            if (ty && ty->kind == NodeKind::PointerType
                                && !ty->children.empty()
                                && ty->children[0]) {
                                const Node* in = ty->children[0].get();
                                return in
                                    && in->kind == NodeKind::QualifiedType
                                    && in->keyword_id == KeywordId::Const;
                            }
                        }
                    }
                }
                return false;
            case NodeKind::MemberAccess:
                // `x.f` — propagate the base's const-ness (a const
                // object's non-const data member is still accessed
                // as const) and union with the field's own declared
                // type.
                if (expr.children.size() >= 2
                    && expr.children[0] && expr.children[1]) {
                    if (ast_receiver_is_const(*expr.children[0])) return true;
                    const Node& f = *expr.children[1];
                    if (f.kind == NodeKind::NameRef
                        && f.resolved_decl && f.resolved_decl->ast_node) {
                        return decl_ast_type_is_const(*f.resolved_decl->ast_node);
                    }
                }
                return false;
            default:
                return false;
        }
    }

    // Same shadowing / ambiguity rules but for methods. Two flat
    // method slots with the same name → ambiguous (covers both the
    // distinct-definitions case and the diamond case where the SAME
    // Function* appears twice via two inheritance paths).
    // `receiver_is_const` lets us disambiguate the `T foo()` /
    // `T foo() const` overload pair by the receiver's const-ness:
    // a const receiver picks the const overload; a non-const
    // receiver prefers the non-const overload but accepts a const
    // fallback. Without this hook, std-container shapes that
    // declare both overloads (`vector::begin`, `unordered_set::end`,
    // …) trip the bare same-name ambiguity check.
    Function* find_method(Class* cls, std::string_view name,
                          bool& out_ambiguous,
                          bool receiver_is_const = false,
                          int call_arg_count = -1) {
        out_ambiguous = false;
        // Helper — when several methods own this class and share the
        // name, prefer the one whose const-qualifier matches the
        // receiver. Treats it as ambiguous only when there's no
        // const-vs-non-const split to disambiguate.
        auto pick_by_const = [&](const std::vector<Function*>& hits)
                                  -> Function* {
            if (hits.size() == 1) return hits.front();
            Function* match = nullptr;
            Function* fallback = nullptr;
            bool match_ambig = false;
            bool fallback_ambig = false;
            for (Function* m : hits) {
                const bool m_const = m->is_const_method;
                if (m_const == receiver_is_const) {
                    if (match) match_ambig = true;
                    else match = m;
                } else if (m_const && !receiver_is_const) {
                    // Non-const receiver may fall back to a const
                    // overload. Multiple fallback candidates is
                    // also a genuine ambiguity — without this the
                    // picker returned whichever overload sorted
                    // last in the class's method list, surfacing as
                    // a wrong-overload dispatch for class-template
                    // member sets where every overload is `const`
                    // (`<string_view>`'s `compare` / `find` /
                    // `starts_with`).
                    if (fallback) fallback_ambig = true;
                    else fallback = m;
                }
            }
            if (match) {
                if (match_ambig) { out_ambiguous = true; return nullptr; }
                return match;
            }
            if (fallback) {
                if (fallback_ambig) { out_ambiguous = true; return nullptr; }
                return fallback;
            }
            return nullptr;
        };

        // Match `call_arg_count` against the method's user-visible
        // param count. When the caller passes `-1` no arity
        // filtering happens — preserves the pre-arity-filter
        // behaviour for callers like operator[] dispatch.
        //
        // Derive arity from the method's source-AST ParamList rather
        // than `m->params.size()` because unnamed parameters
        // (`int (T) const`) are *skipped* during IR param lowering
        // — they don't end up in `m->params` and would under-count
        // the user-visible arity, filtering out otherwise-valid
        // candidates. The AST ParamList is the source of truth.
        // Also handles trailing default args (accept any count
        // between `required` and `total`).
        //
        // When the AST shape is unreadable (no ast_back, no
        // ParamList at the expected position) the candidate is
        // kept — preferring a possibly-wrong dispatch over a hard
        // "method not found".
        auto arity_matches = [&](Function* m) -> bool {
            if (call_arg_count < 0) return true;
            if (!m->ast_back) return true;
            const Node& fn_ast = *m->ast_back;
            const Node* param_list = nullptr;
            if ((fn_ast.kind == NodeKind::FuncDef
                  || fn_ast.kind == NodeKind::FuncDecl)
                && fn_ast.children.size() >= 3
                && fn_ast.children[2]
                && fn_ast.children[2]->kind == NodeKind::ParamList) {
                param_list = fn_ast.children[2].get();
            }
            if (!param_list) return true;
            int total = 0;
            int required = 0;
            for (const auto& pd : param_list->children) {
                if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                ++total;
                const bool has_default = pd->children.size() >= 3
                                          && pd->children[2];
                if (!has_default) ++required;
            }
            return call_arg_count >= required && call_arg_count <= total;
        };

        // Two-tier selection: gather by name (existing behaviour),
        // then filter by arity ONLY when arity-filtering would leave
        // at least one candidate. This avoids regressing call sites
        // where the AST-shape heuristic can't read a ParamList off
        // synthesised / inherited methods (the candidate set then
        // looks empty and we'd hard-fail with "method not found",
        // worse than the pre-fix wrong-overload dispatch).
        auto filter_by_arity = [&](std::vector<Function*>& hits) {
            if (hits.size() <= 1) return;
            std::vector<Function*> kept;
            kept.reserve(hits.size());
            for (Function* m : hits) {
                if (arity_matches(m)) kept.push_back(m);
            }
            if (!kept.empty()) hits = std::move(kept);
        };

        std::vector<Function*> own_hits;
        for (Function* m : cls->methods) {
            if (m->owning_class == cls && m->name == name) {
                own_hits.push_back(m);
            }
        }
        if (!own_hits.empty()) {
            filter_by_arity(own_hits);
            return pick_by_const(own_hits);
        }

        std::vector<Function*> inherited_hits;
        for (Function* m : cls->methods) {
            if (m->name == name) inherited_hits.push_back(m);
        }
        if (inherited_hits.empty()) return nullptr;
        filter_by_arity(inherited_hits);
        return pick_by_const(inherited_hits);
    }

    Class* class_of(const IrNode& expr) {
        if (!expr.type) return nullptr;
        if (expr.type->kind == TypeKind::Struct) return expr.type->class_def;
        if ((expr.type->kind == TypeKind::Pointer
              || expr.type->kind == TypeKind::Reference)
             && expr.type->pointee
             && expr.type->pointee->kind == TypeKind::Struct) {
            return expr.type->pointee->class_def;
        }
        return nullptr;
    }

    IrNodePtr lower_member_access(const Node& n) {
        // MemberAccess shape: punct_id carries `.` or `->`;
        // children are (object, NameRef field).
        if (n.children.size() < 2) {
            return placeholder(n, "member-access missing parts");
        }
        const Node& obj_ast = *n.children[0];
        const Node& field_ast = *n.children[1];
        if (field_ast.kind != NodeKind::NameRef) {
            return placeholder(n, "member-access name not NameRef");
        }
        IrNodePtr obj_ir = lower_expr(obj_ast);
        if (!obj_ir) return placeholder(n, "member-access obj didn't lower");
        // `->` arrow access requires deref first.
        if (n.punct_id == PunctuatorId::Arrow) {
            auto deref = make_node(IrKind::UnaryOp, n);
            deref->un_op = UnOp::Deref;
            if (obj_ir->type
                && (obj_ir->type->kind == TypeKind::Pointer
                     || obj_ir->type->kind == TypeKind::Reference)
                && obj_ir->type->pointee) {
                deref->type = obj_ir->type->pointee;
            }
            obj_ir = to_rvalue(std::move(obj_ir));
            deref->children.push_back(std::move(obj_ir));
            obj_ir = std::move(deref);
        }
        Class* cls = class_of(*obj_ir);
        if (!cls) return placeholder(n, "member-access on non-class type");

        // A class-typed prvalue (e.g. a call returning `T` by value)
        // needs an addressable identity before we can index a field
        // out of it. Materialise into a hidden temp; its dtor fires
        // at the enclosing block's scope exit.
        obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);

        std::vector<std::size_t> path;
        bool ambiguous = false;
        if (find_field(cls, field_ast.text, path, ambiguous)) {
            return build_field_chain(std::move(obj_ir), cls, path,
                                      /*subobj_after_first=*/true, n);
        }
        if (ambiguous) {
            emit_ambiguous_member(n, *cls, field_ast.text);
            return placeholder(n, "ambiguous member access");
        }
        // Static data member accessed through an instance — the
        // instance is irrelevant ([expr.ref]/3 lets the access fold
        // to the static variable directly). Look up the name in the
        // class's scope; if it's a constexpr Variable with a literal
        // init, return the literal — same shape as the qualified-
        // name path does for `Cls::name`.
        if (cls->ast_back) {
            if (Scope* cls_scope = st_.scope_for(cls->ast_back)) {
                if (const auto* hit = cls_scope->find_direct(field_ast.text)) {
                    for (const Declaration* sd : *hit) {
                        if (!sd || sd->kind != DeclKind::Variable
                            || !sd->is_constexpr || !sd->ast_node) continue;
                        const Node* vd = sd->ast_node;
                        if (vd->kind != NodeKind::VarDecl
                            || vd->children.size() < 3
                            || !vd->children[2]) continue;
                        const Node& init = *vd->children[2];
                        if (init.kind == NodeKind::IntegerLit) {
                            auto out = make_node(IrKind::IntConst, n);
                            out->int_value = init.int_value;
                            out->type = module_->types.int_t(32, true);
                            return out;
                        }
                        if (init.kind == NodeKind::BoolLit) {
                            auto out = make_node(IrKind::BoolConst, n);
                            out->bool_value =
                                (init.keyword_id == KeywordId::True);
                            out->type = module_->types.bool_t();
                            return out;
                        }
                        if (init.kind == NodeKind::FloatLit) {
                            auto out = make_node(IrKind::FloatConst, n);
                            out->float_value = init.float_value;
                            out->type = module_->types.float_t(64);
                            return out;
                        }
                    }
                }
            }
        }
        // Could be a bare method-reference like `obj.foo` outside a
        // call. We don't model first-class function references in IR
        // yet; defer.
        return placeholder(n, "member is not a data field");
    }

    IrNodePtr lower_subscript_expr(const Node& n) {
        if (n.children.size() < 2) {
            return placeholder(n, "subscript missing parts");
        }
        // `arr[k]` after `arr` was substituted to its `InitList`-shape
        // init (constexpr array local / global folded into a static_
        // assert): if the index folds to a constant integer literal,
        // forward the matching element directly. The generic subscript
        // path can't reach an InitList base — it has no array / pointer
        // type. Without this, `static_assert(arr[0] == 10);` for a
        // constexpr array trips the "subscript: base has no type"
        // placeholder.
        if (n.children[0] && n.children[0]->kind == NodeKind::InitList
            && n.children[1]) {
            const Node* idx_ast = n.children[1].get();
            if (idx_ast->kind == NodeKind::IntegerLit) {
                const std::int64_t k = idx_ast->int_value;
                const Node& il = *n.children[0];
                if (k >= 0
                    && static_cast<std::size_t>(k) < il.children.size()
                    && il.children[static_cast<std::size_t>(k)]) {
                    return lower_expr(*il.children[static_cast<std::size_t>(k)]);
                }
            }
        }
        // Class-typed receiver with overloaded `operator[]`: the
        // overload resolver pins the chosen method on `n.resolved_decl`.
        // Lower as a member-call on the base — the IR has no first-
        // class subscript-operator node, so we route through the same
        // `Call(method, &this, idx)` shape used for `a.foo(idx)`.
        if (n.resolved_decl && n.resolved_decl->ast_node) {
            const Node& fn_ast = *n.resolved_decl->ast_node;
            if ((fn_ast.kind == NodeKind::FuncDef
                  || fn_ast.kind == NodeKind::FuncDecl)
                && n.resolved_decl->owning_scope
                && n.resolved_decl->owning_scope->kind == ScopeKind::Class) {
                auto it = fn_ast_to_ir_.find(&fn_ast);
                if (it != fn_ast_to_ir_.end()) {
                    Function* method = it->second;
                    IrNodePtr recv = lower_expr(*n.children[0]);
                    IrNodePtr arg  = to_rvalue(lower_expr(*n.children[1]));
                    if (!recv || !arg) {
                        return placeholder(n, "subscript: child didn't lower");
                    }
                    recv = materialize_if_class_prvalue(std::move(recv), n);
                    auto this_addr = make_node(IrKind::UnaryOp, n);
                    this_addr->un_op = UnOp::AddrOf;
                    if (recv->type) {
                        this_addr->type = module_->types.pointer_to(recv->type);
                    }
                    this_addr->children.push_back(std::move(recv));
                    auto call = make_node(IrKind::Call, n);
                    call->callee = method;
                    call->type = method->return_type;
                    call->children.push_back(std::move(this_addr));
                    call->children.push_back(std::move(arg));
                    return call;
                }
            }
        }
        IrNodePtr base = lower_expr(*n.children[0]);
        IrNodePtr idx  = to_rvalue(lower_expr(*n.children[1]));
        if (!base || !idx) return placeholder(n, "subscript: child didn't lower");
        if (!base->type) return placeholder(n, "subscript: base has no type");
        TypePtr elem_type;
        // Auto-deref a Reference-to-array. `int (&a)[N]` parameters,
        // alias-bound references etc. — the receiver Value is the
        // underlying array, just reached through a Reference cell.
        // The interpreter's `place_of(VarRef)` for Reference type
        // already returns the referenced cell, so we just unwrap the
        // type slot before checking Array/Pointer shape.
        TypePtr probe = base->type;
        if (probe->kind == TypeKind::Reference && probe->pointee) {
            probe = probe->pointee;
        }
        if (probe->kind == TypeKind::Array) {
            elem_type = probe->array.elem;
        } else if (probe->kind == TypeKind::Pointer) {
            elem_type = probe->pointee;
            // Pointer indexing needs the pointer's rvalue (the
            // address) — the FieldAccess-like array form keeps the
            // base as an lvalue.
            base = to_rvalue(std::move(base));
        } else if (probe->kind == TypeKind::Struct && probe->class_def) {
            // Class-typed receiver: `try_member_operator` in the
            // resolver bails on TemplateId-typed receivers (e.g.
            // `std::array<int, 3>`), so `n.resolved_decl` may be
            // unset. Mirror lower_call_expr's member-access path —
            // find `operator[]` by name on the receiver's class.
            bool ambig = false;
            if (Function* method =
                    find_method(probe->class_def, "operator[]", ambig,
                                 /*receiver_is_const=*/false)) {
                base = materialize_if_class_prvalue(std::move(base), n);
                auto this_addr = make_node(IrKind::UnaryOp, n);
                this_addr->un_op = UnOp::AddrOf;
                if (base->type) {
                    this_addr->type = module_->types.pointer_to(base->type);
                }
                this_addr->children.push_back(std::move(base));
                auto call = make_node(IrKind::Call, n);
                call->callee = method;
                call->type = method->return_type;
                call->children.push_back(std::move(this_addr));
                call->children.push_back(std::move(idx));
                return call;
            }
            return placeholder(n, "subscript: base is not array or pointer");
        } else {
            return placeholder(n, "subscript: base is not array or pointer");
        }
        auto out = make_node(IrKind::Subscript, n);
        out->type = elem_type;
        out->children.push_back(std::move(base));
        out->children.push_back(std::move(idx));
        return out;
    }

    IrNodePtr lower_new_expr(const Node& n) {
        if (n.children.empty()) return placeholder(n, "new missing type");
        const Node& type_n = *n.children[0];
        // Array form `new T[N]` — type_n is `ArrayType(T, N)`. The
        // result type is `Pointer(T)` (decayed), and N rides along as
        // a child expression so the count can in principle be
        // computed at runtime. V1 only sees literal counts because
        // `lower_type` already required that for the type form.
        if (type_n.kind == NodeKind::ArrayType) {
            if (type_n.children.size() < 2) {
                return placeholder(n, "array new missing element type or count");
            }
            TypePtr elem = lower_type(*type_n.children[0]);
            if (!elem) return placeholder(n, "array new: elem didn't lower");
            auto count = to_rvalue(lower_expr(*type_n.children[1]));
            if (!count) return placeholder(n, "array new: count didn't lower");
            auto out = make_node(IrKind::New, n);
            out->type = module_->types.pointer_to(elem);
            if (elem->kind == TypeKind::Struct) {
                out->class_ref = elem->class_def;
            }
            out->children.push_back(std::move(count));
            return out;
        }
        TypePtr pointee = lower_type(type_n);
        if (!pointee) return placeholder(n, "new: type didn't lower");
        auto out = make_node(IrKind::New, n);
        out->type = module_->types.pointer_to(pointee);
        if (pointee->kind == TypeKind::Struct) {
            out->class_ref = pointee->class_def;
        }
        // CB-68 precursor — `new int(42)` carries the init expression
        // in the second NewExpr child (`(IntegerLit 42)` wrapped in
        // a ParenExpr / ArgList). Lower it as a scalar init and
        // stash on the New IR node as the FIRST child; eval_new sees
        // `int_value == 2` and uses children[0] as the init rvalue
        // (rather than count). Class-with-ctor `new T(args)` is a
        // separate codepath — the front-end already routes those
        // through Construct prvalues + Materialize; this branch
        // handles only scalar / aggregate inits.
        if (n.children.size() >= 2 && n.children[1]
            && pointee->kind != TypeKind::Struct) {
            const Node& init_n = *n.children[1];
            const Node* init_expr = &init_n;
            if (init_n.kind == NodeKind::ParenExpr
                && !init_n.children.empty()
                && init_n.children[0]) {
                init_expr = init_n.children[0].get();
            } else if (init_n.kind == NodeKind::ArgList
                       && !init_n.children.empty()
                       && init_n.children[0]) {
                init_expr = init_n.children[0].get();
            }
            if (auto init_ir = to_rvalue(lower_expr(*init_expr))) {
                out->int_value = 2;  // scalar-with-init marker
                out->children.push_back(std::move(init_ir));
            }
        }
        return out;
    }

    IrNodePtr lower_delete_expr(const Node& n) {
        if (n.children.empty()) return placeholder(n, "delete missing operand");
        auto ptr = to_rvalue(lower_expr(*n.children[0]));
        auto out = make_node(IrKind::Delete, n);
        out->type = module_->types.void_t();
        // `int_value == 1` flags array form; the interp side reads
        // it to walk the per-element dtors and to consult the heap
        // pool's element-count side table.
        out->int_value = n.is_pack ? 1 : 0;
        out->children.push_back(std::move(ptr));
        return out;
    }

    void emit_ambiguous_member(const Node& src, const Class& cls,
                               std::string_view name) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(src.start_loc.line);
        loc.column = static_cast<std::uint32_t>(src.start_loc.column);
        diag_.error(loc, "ambiguous member '" + std::string(name)
                              + "' in '" + std::string(cls.name)
                              + "' — non-virtual inheritance yields"
                                " multiple subobjects");
    }

    IrNodePtr lower_call_expr(const Node& n) {
        if (n.children.size() < 2) return placeholder(n, "call-expr missing parts");
        const Node& callee = *n.children[0];

        // Free call (or static-resolved member call) via NameRef.
        // TemplateId callees (`f<args>(call_args)`) share the path —
        // `resolve_callee` has pinned `resolved_decl` on both the
        // TemplateId itself and its inner NameRef, so the standard
        // NameRef-style lookup uses the inner one. QualifiedName
        // callees (`std::meta::identifier_of(r)`) also share the
        // path — `resolve_callee` pins `resolved_decl` on the
        // QualifiedName and its leaf NameRef child.
        if (callee.kind == NodeKind::NameRef
            || callee.kind == NodeKind::TemplateId
            || callee.kind == NodeKind::QualifiedName) {
            const Node* name_node = (callee.kind == NodeKind::NameRef)
                ? &callee
                : (callee.children.empty() ? nullptr
                                            : (callee.kind == NodeKind::QualifiedName
                                                ? callee.children.back().get()
                                                : callee.children[0].get()));
            const Declaration* resolved = callee.resolved_decl;
            if (!resolved && name_node) resolved = name_node->resolved_decl;
            Function* target = nullptr;
            if (resolved && resolved->ast_node) {
                auto it = fn_ast_to_ir_.find(resolved->ast_node);
                if (it != fn_ast_to_ir_.end()) target = it->second;
            }
            // Fallback for synth call sites that don't pre-populate
            // `resolved_decl` (e.g. `lower_coroutines` emitting
            // `__cpplet_set_current_frame(__frame)`): walk the scope
            // chain by name. Filter the candidate set by arity when
            // we know the call's argument count — a class with two
            // overloads (e.g. `compare(X)` + `compare(int, X)`)
            // would otherwise route every unqualified call to the
            // first overload in source order, regardless of how
            // many args the caller supplied. CB-35.
            if (!target && current_scope_ && name_node
                && name_node->kind == NodeKind::NameRef) {
                LookupRequest req;
                req.path = {name_node->text};
                req.from_scope = current_scope_;
                req.kind = LookupKind::Ordinary;
                LookupResult res = lookup(st_, req);
                int call_arg_count = -1;
                if (n.children.size() >= 2 && n.children[1]
                    && n.children[1]->kind == NodeKind::ArgList) {
                    call_arg_count = static_cast<int>(
                        n.children[1]->children.size());
                }
                auto arity_ok = [call_arg_count](const Declaration* d) {
                    if (call_arg_count < 0) return true;
                    if (!d || !d->ast_node) return true;
                    const Node& fa = *d->ast_node;
                    const Node* pl = nullptr;
                    if ((fa.kind == NodeKind::FuncDef
                          || fa.kind == NodeKind::FuncDecl)
                        && fa.children.size() >= 3
                        && fa.children[2]
                        && fa.children[2]->kind == NodeKind::ParamList) {
                        pl = fa.children[2].get();
                    }
                    if (!pl) return true;
                    int total = 0;
                    int required = 0;
                    for (const auto& pd : pl->children) {
                        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                        ++total;
                        const bool has_default = pd->children.size() >= 3
                                                  && pd->children[2];
                        if (!has_default) ++required;
                    }
                    return call_arg_count >= required
                        && call_arg_count <= total;
                };
                if (res.found_any() && !res.is_ambiguous) {
                    for (const Declaration* d : res.candidates) {
                        if (d && d->ast_node && arity_ok(d)) {
                            auto it = fn_ast_to_ir_.find(d->ast_node);
                            if (it != fn_ast_to_ir_.end()) {
                                target = it->second;
                                break;
                            }
                        }
                    }
                }
            }
            if (!target) {
                // Indirect call through a variable of function-pointer
                // type — `int (*fp)(int) = &f; fp(42);`. Lower the
                // callee NameRef to a VarRef (pointer rvalue) and
                // emit a `Call` with `callee == nullptr` and the
                // callee expr as the first child. Skip TemplateId /
                // QualifiedName forms — those don't appear in this
                // shape and the picker has its own error reporting.
                if (callee.kind == NodeKind::NameRef) {
                    IrNodePtr fp_expr = lower_expr(callee);
                    if (fp_expr && fp_expr->type
                        && fp_expr->type->kind == TypeKind::Pointer
                        && fp_expr->type->pointee
                        && fp_expr->type->pointee->kind == TypeKind::Function) {
                        TypePtr fn_t = fp_expr->type->pointee;
                        auto out = make_node(IrKind::Call, n);
                        out->callee = nullptr;
                        out->type = fn_t->return_type;
                        out->children.push_back(to_rvalue(std::move(fp_expr)));
                        lower_call_args(n, *out, /*this_arg=*/nullptr);
                        return out;
                    }
                }
                // Callable-object dispatch: `cmp(args)` where `cmp` is a
                // class-type variable carrying `operator()`. The
                // semantic phase routed the call to that operator
                // (resolved_decl points at a method of the primary
                // template's class), but the IR Function for the
                // operator only exists on the instantiated class
                // — `fn_ast_to_ir_` keyed on the primary's AST misses
                // it. Re-look up the receiver variable, find
                // `operator()` on its CONCRETE class, and synthesise
                // the implicit-`this` member call directly. Same
                // shape the dedicated lambda lowering uses when
                // `auto f = lambda; f(args);`.
                if (callee.kind == NodeKind::NameRef && current_scope_) {
                    Variable* recv_var = nullptr;
                    for (Scope* s = current_scope_; s != nullptr; s = s->parent) {
                        const auto* decls = s->find_direct(callee.text);
                        if (!decls) continue;
                        for (Declaration* d : *decls) {
                            if (d->kind != DeclKind::Variable) continue;
                            auto it = var_map_.find(d);
                            if (it != var_map_.end()) {
                                recv_var = it->second;
                                break;
                            }
                        }
                        if (recv_var) break;
                    }
                    if (recv_var && recv_var->type
                        && recv_var->type->kind == TypeKind::Struct
                        && recv_var->type->class_def) {
                        Class* cls = recv_var->type->class_def;
                        bool ambiguous = false;
                        int operator_arg_count = -1;
                        if (n.children.size() >= 2 && n.children[1]
                            && n.children[1]->kind == NodeKind::ArgList) {
                            operator_arg_count = static_cast<int>(
                                n.children[1]->children.size());
                        }
                        Function* method = find_method(cls,
                                                        std::string_view("operator()"),
                                                        ambiguous,
                                                        /*receiver_is_const=*/false,
                                                        operator_arg_count);
                        if (method) {
                            auto var_ref = make_node(IrKind::VarRef, n);
                            var_ref->var_ref = recv_var;
                            var_ref->type = recv_var->type;
                            auto this_addr = make_node(IrKind::UnaryOp, n);
                            this_addr->un_op = UnOp::AddrOf;
                            this_addr->type =
                                module_->types.pointer_to(recv_var->type);
                            this_addr->children.push_back(std::move(var_ref));
                            auto out = make_node(IrKind::Call, n);
                            out->callee = method;
                            out->type = method->return_type;
                            out->children.push_back(std::move(this_addr));
                            lower_call_args(n, *out, /*this_arg=*/nullptr);
                            return out;
                        }
                    }
                }
                // `T{args}` / `T(args)` brace-init or functional-cast
                // prvalue: the callee names a class type, the args are
                // either an `InitList` (from the `brace-construct-expr`
                // parser rule) or an `ArgList`.
                //
                // Two construction paths:
                //   (a) `T` has a user-declared ctor whose param types
                //       match the args — emit a `Construct` with both
                //       `class_ref` and `callee` (the ctor) set, plus
                //       a fresh `var_ref` for the temp the ctor writes
                //       into. The interp default-inits the temp, calls
                //       the ctor with `&temp` as `this`, and yields
                //       the temp's value. Required for `T(args)` in a
                //       return / arg / VarDecl-init position — without
                //       it the args end up shoved into struct fields
                //       as aggregate-init values, which silently
                //       miscompiles ctors that need to forward (e.g.
                //       `make_pair`-style perfect forwarders return
                //       `P<T1,T2>(static_cast<T1&&>(t), …)` whose
                //       Reference-typed args otherwise overwrite the
                //       int field slots with their `Value*` payload).
                //   (b) No matching ctor — fall back to the aggregate-
                //       init `lower_class_construct` path.
                TypePtr cls_type = lower_type(callee);
                if (cls_type && cls_type->kind == TypeKind::Struct
                    && cls_type->class_def
                    && n.children.size() >= 2 && n.children[1]) {
                    const Node& args = *n.children[1];
                    if (args.kind == NodeKind::InitList
                        || args.kind == NodeKind::ArgList) {
                        // Try ctor-call path first. Designated-init
                        // (`T{.field = val}`) stays in aggregate-init
                        // territory per [dcl.init.aggr]/3, so skip the
                        // ctor probe for it.
                        bool has_designated = false;
                        for (const auto& c : args.children) {
                            if (c && c->kind == NodeKind::DesignatedInit) {
                                has_designated = true;
                                break;
                            }
                        }
                        if (!has_designated) {
                            std::vector<IrNodePtr> arg_irs;
                            std::vector<TypePtr>   arg_types;
                            bool args_ok = true;
                            for (const auto& c : args.children) {
                                if (!c) continue;
                                IrNodePtr ir = lower_expr(*c);
                                if (!ir) { args_ok = false; break; }
                                arg_types.push_back(ir->type);
                                arg_irs.push_back(std::move(ir));
                            }
                            if (args_ok) {
                                Function* ctor = pick_constructor(
                                    cls_type->class_def, arg_types);
                                // Member-template ctor fallback —
                                // same shape as
                                // `build_class_ctor_call_block`'s
                                // VarDecl path. CB-72 surfaces here
                                // when the template-ctor call lands
                                // on a temporary
                                // (`return refwrap<T>(t);` inside
                                // `std::ref`), not on a VarDecl.
                                // Gated to single-arg shape: span /
                                // pair / tuple have multiple viable
                                // 2+ arg template ctors and the
                                // first-deduction-wins picker would
                                // route through the wrong one,
                                // breaking aggregate-init paths
                                // that already worked.
                                if (!ctor && arg_irs.size() == 1) {
                                    ctor = try_instantiate_ctor_template(
                                        cls_type->class_def, args, n);
                                }
                                // Only route through the ctor-call path
                                // when the picked ctor has a user-
                                // written body in the source — pure
                                // declarations (`CtorDecl`) and
                                // `= default`-defined ctors (e.g.
                                // `allocator<T>()` from <memory>)
                                // have no executable body and would
                                // otherwise hit a "no body" trap in
                                // the interp. The body itself may
                                // still be unlowered at this point
                                // (lowering order is iterative), so
                                // we probe the AST shape rather than
                                // `ctor->body`.
                                if (ctor && ctor->ast_back) {
                                    const Node& cb = *ctor->ast_back;
                                    if (cb.kind != NodeKind::CtorDef
                                        || cb.is_defaulted) {
                                        ctor = nullptr;
                                    }
                                } else if (ctor) {
                                    ctor = nullptr;
                                }
                                if (ctor && current_fn_) {
                                    auto var = std::make_unique<Variable>();
                                    std::string nm = "__tmp_";
                                    nm.append(std::to_string(temp_counter_++));
                                    var->name = st_.intern(nm);
                                    var->type = cls_type;
                                    var->start_loc = n.start_loc;
                                    var->ast_back = &n;
                                    Variable* tmp = var.get();
                                    current_fn_->locals.push_back(std::move(var));
                                    if (!block_locals_.empty()) {
                                        block_locals_.back().push_back(tmp);
                                    }
                                    auto cn = make_node(IrKind::Construct, n);
                                    cn->class_ref = cls_type->class_def;
                                    cn->callee = ctor;
                                    cn->var_ref = tmp;
                                    cn->type = cls_type;
                                    for (std::size_t i = 0;
                                          i < arg_irs.size(); ++i) {
                                        TypePtr ref_type = nullptr;
                                        const std::size_t pidx = i + 1;
                                        if (pidx < ctor->params.size()) {
                                            const Variable* pv =
                                                ctor->params[pidx].get();
                                            if (pv && pv->type
                                                && pv->type->kind
                                                    == TypeKind::Reference) {
                                                ref_type = pv->type;
                                            }
                                        }
                                        if (ref_type) {
                                            cn->children.push_back(
                                                bind_ref(std::move(arg_irs[i]),
                                                          ref_type, n));
                                        } else {
                                            // Non-reference ctor param: read
                                            // the arg as a value. If the
                                            // lowered arg is a Reference
                                            // (e.g. forwarded via
                                            // `static_cast<T&&>(t)`), the
                                            // standard ref-binding lvalue-
                                            // to-rvalue must peel one
                                            // Reference layer; existing
                                            // `to_rvalue` only fires for
                                            // structural lvalue kinds and
                                            // would leave the
                                            // `AddrOf(VarRef)` Reference
                                            // shape unwrapped, so the int
                                            // ctor param would receive a
                                            // `Value*` payload. Wrap with
                                            // LValueToRValue + an inner
                                            // Deref so the interp reads the
                                            // referent's value.
                                            IrNodePtr arg = std::move(arg_irs[i]);
                                            if (arg && arg->type
                                                && arg->type->kind
                                                    == TypeKind::Reference
                                                && arg->kind == IrKind::UnaryOp
                                                && arg->un_op == UnOp::AddrOf) {
                                                // `AddrOf(lvalue)` carrying
                                                // a Reference type — peel
                                                // by reading the inner
                                                // lvalue directly.
                                                if (!arg->children.empty()
                                                    && arg->children[0]) {
                                                    arg = std::move(
                                                        arg->children[0]);
                                                }
                                            }
                                            cn->children.push_back(
                                                to_rvalue(std::move(arg)));
                                        }
                                    }
                                    return cn;
                                }
                            }
                        }
                        if (auto built = lower_class_construct(
                                args, cls_type->class_def, cls_type)) {
                            return built;
                        }
                    }
                }
                // Value-init / functional-cast through a NameRef /
                // QualifiedName that alias-chases to a builtin
                // scalar: `using char_type = char; char_type()` per
                // [dcl.init]/8 — the alias-routed form lands here
                // because lookup found no Function target. The
                // BuiltinType functional-cast branch below already
                // handles `int()` directly; build a fresh callee
                // node so it fires here too. Without this the alias
                // path silently lands at "call target unresolved".
                if ((callee.kind == NodeKind::NameRef
                      || callee.kind == NodeKind::QualifiedName)
                    && n.children.size() >= 2
                    && n.children[1]
                    && n.children[1]->kind == NodeKind::ArgList) {
                    TypePtr alias_t = lower_type(callee);
                    if (alias_t
                        && (alias_t->kind == TypeKind::Int
                             || alias_t->kind == TypeKind::Float
                             || alias_t->kind == TypeKind::Bool)) {
                        const Node& args = *n.children[1];
                        if (args.children.empty()) {
                            // Value-init: zero of target type.
                            if (alias_t->kind == TypeKind::Float) {
                                auto z = make_node(IrKind::FloatConst, n);
                                z->float_value = 0.0;
                                z->type = alias_t;
                                return z;
                            }
                            if (alias_t->kind == TypeKind::Bool) {
                                auto z = make_node(IrKind::BoolConst, n);
                                z->bool_value = false;
                                z->type = alias_t;
                                return z;
                            }
                            auto z = make_node(IrKind::IntConst, n);
                            z->int_value = 0;
                            z->type = alias_t;
                            return z;
                        }
                        if (args.children.size() == 1
                            && args.children[0]) {
                            IrNodePtr inner = to_rvalue(
                                lower_expr(*args.children[0]));
                            if (!inner) {
                                return placeholder(n,
                                    "functional-cast operand didn't lower");
                            }
                            const bool target_is_fp =
                                alias_t->kind == TypeKind::Float;
                            const bool target_is_int =
                                alias_t->kind == TypeKind::Int
                                || alias_t->kind == TypeKind::Bool;
                            const bool inner_is_fp =
                                inner->type
                                && inner->type->kind == TypeKind::Float;
                            const bool inner_is_int =
                                inner->type
                                && (inner->type->kind == TypeKind::Int
                                     || inner->type->kind == TypeKind::Bool);
                            if ((target_is_fp && inner_is_int)
                                || (target_is_int && inner_is_fp)) {
                                auto cv = make_node(IrKind::Convert, n);
                                cv->type = alias_t;
                                cv->children.push_back(std::move(inner));
                                return cv;
                            }
                            inner->type = alias_t;
                            return inner;
                        }
                    }
                }
                return placeholder(n, "call target unresolved");
            }
            // Callable-object dispatch via NameRef-pinned method: the
            // semantic phase resolved a primary class-template's
            // `operator()` for `cmp(args)`. `fn_ast_to_ir_` keyed on
            // the primary AST has nonetheless found the matching IR
            // Function (e.g. an instantiated specialisation copied
            // the primary's `ast_node` over). The receiver variable
            // sits in scope under the same name as the callee; pull
            // it back out and prepend the `this` pointer to the args.
            if (target->owning_class && callee.kind == NodeKind::NameRef
                && current_scope_) {
                Variable* recv_var = nullptr;
                for (Scope* s = current_scope_; s != nullptr; s = s->parent) {
                    const auto* decls = s->find_direct(callee.text);
                    if (!decls) continue;
                    for (Declaration* d : *decls) {
                        if (d->kind != DeclKind::Variable) continue;
                        auto it = var_map_.find(d);
                        if (it != var_map_.end()) {
                            recv_var = it->second;
                            break;
                        }
                    }
                    if (recv_var) break;
                }
                if (recv_var && recv_var->type
                    && recv_var->type->kind == TypeKind::Struct
                    && recv_var->type->class_def) {
                    auto var_ref = make_node(IrKind::VarRef, n);
                    var_ref->var_ref = recv_var;
                    var_ref->type = recv_var->type;
                    auto this_addr = make_node(IrKind::UnaryOp, n);
                    this_addr->un_op = UnOp::AddrOf;
                    this_addr->type =
                        module_->types.pointer_to(recv_var->type);
                    this_addr->children.push_back(std::move(var_ref));
                    auto out = make_node(IrKind::Call, n);
                    out->callee = target;
                    out->type = target->return_type;
                    out->children.push_back(std::move(this_addr));
                    lower_call_args(n, *out, /*this_arg=*/nullptr);
                    return out;
                }
                // Receiver variable found but its type couldn't be
                // lowered (e.g. `ns::probe<>` for which TemplateId
                // lookup falls short). The method has owning_class
                // set so it expects `this`, but we have nothing
                // typed to point at. Fall back to the unbound-`this`
                // shape — the body must not actually dereference
                // `this` for this to be valid; the
                // tree-interp `call()` path nulls the slot in that
                // case and continues. Required by callable-object
                // dispatch when receiver-type lowering hasn't caught
                // up to the templated-class shape.
                if (recv_var) {
                    auto var_ref = make_node(IrKind::VarRef, n);
                    var_ref->var_ref = recv_var;
                    var_ref->type = recv_var->type;
                    auto this_addr = make_node(IrKind::UnaryOp, n);
                    this_addr->un_op = UnOp::AddrOf;
                    this_addr->children.push_back(std::move(var_ref));
                    auto out = make_node(IrKind::Call, n);
                    out->callee = target;
                    out->type = target->return_type;
                    out->children.push_back(std::move(this_addr));
                    lower_call_args(n, *out, /*this_arg=*/nullptr);
                    return out;
                }
                // Constructor disguised as a call-by-class-name —
                // `return X(size_ / 2);` inside an `X::method()`
                // body resolves to `X::X(...)`. The implicit-`this`
                // path below would mis-thread the enclosing method's
                // `this` as the ctor's receiver, ending up writing
                // through the caller's object instead of allocating
                // a new temp. Emit a Construct node here that
                // allocates a fresh local temp and calls the ctor
                // on it — same shape the `!target` Construct branch
                // below uses for the no-resolver-pin case.
                //
                // Re-pick the ctor by arg types (don't trust the
                // resolver-pinned `target`): for a class with
                // multiple ctors the resolver may have landed on
                // the default ctor (`X()`) for a 0-arg name
                // reference, and `target` would carry that even
                // when the call has 2+ args. `pick_constructor`
                // narrows by arity AND by parameter-type score.
                if (target && target->is_constructor && current_fn_
                    && target->owning_class
                    && n.children.size() >= 2 && n.children[1]
                    && (n.children[1]->kind == NodeKind::ArgList
                         || n.children[1]->kind == NodeKind::InitList)) {
                    Class* tcls = target->owning_class;
                    TypePtr tcls_t = module_->types.struct_of(tcls);
                    const Node& args = *n.children[1];
                    std::vector<IrNodePtr> arg_irs;
                    std::vector<TypePtr> arg_types;
                    arg_irs.reserve(args.children.size());
                    arg_types.reserve(args.children.size());
                    bool args_ok = true;
                    for (const auto& c : args.children) {
                        if (!c) continue;
                        IrNodePtr ir = lower_expr(*c);
                        if (!ir) { args_ok = false; break; }
                        arg_types.push_back(ir->type);
                        arg_irs.push_back(std::move(ir));
                    }
                    Function* picked = nullptr;
                    if (args_ok) {
                        picked = pick_constructor(tcls, arg_types);
                    }
                    if (picked) {
                        auto var = std::make_unique<Variable>();
                        std::string nm = "__tmp_";
                        nm.append(std::to_string(temp_counter_++));
                        var->name = st_.intern(nm);
                        var->type = tcls_t;
                        var->start_loc = n.start_loc;
                        var->ast_back = &n;
                        Variable* tmp = var.get();
                        current_fn_->locals.push_back(std::move(var));
                        if (!block_locals_.empty()) {
                            block_locals_.back().push_back(tmp);
                        }
                        auto cn = make_node(IrKind::Construct, n);
                        cn->class_ref = tcls;
                        cn->callee = picked;
                        cn->var_ref = tmp;
                        cn->type = tcls_t;
                        for (std::size_t i = 0; i < arg_irs.size(); ++i) {
                            TypePtr ref_t = nullptr;
                            const std::size_t pidx = i + 1;
                            if (pidx < picked->params.size()) {
                                const Variable* pv = picked->params[pidx].get();
                                if (pv && pv->type
                                    && pv->type->kind == TypeKind::Reference) {
                                    ref_t = pv->type;
                                }
                            }
                            if (ref_t) {
                                cn->children.push_back(
                                    bind_ref(std::move(arg_irs[i]), ref_t, n));
                            } else {
                                cn->children.push_back(
                                    to_rvalue(std::move(arg_irs[i])));
                            }
                        }
                        return cn;
                    }
                }
                // Implicit-`this` call from inside another method body:
                // `m()` resolves to a method of the enclosing class
                // and there's no shadowing variable in scope. The
                // standard contract is identical to `this->m()`. Use
                // the current method's `this` param as the receiver.
                // Without this, IR emits a bare `Call(method, args)`
                // and the tree-interp leaves `this` null, surfacing
                // as a null-deref the moment the callee touches a
                // field. Required for any std-lib class with a
                // method-calls-method internal split (vector's
                // `push_back` → `_grow_storage` is the trigger).
                if (this_var_ && current_class_
                    && target->owning_class == current_class_) {
                    // Re-pick when the resolved target has a const
                    // sibling and our enclosing method is const —
                    // the implicit `this` is `const T*` in that
                    // case, and the const overload is the well-
                    // formed pick. The resolver doesn't track this
                    // today, so do it here. find_method is happy
                    // with a const receiver picking a non-const
                    // overload as a last resort (matches the
                    // `pick_by_const` fallback shape).
                    if (current_fn_ && current_fn_->is_const_method
                        && !target->is_const_method) {
                        bool ambig = false;
                        if (Function* alt = find_method(
                                current_class_, target->name, ambig,
                                /*receiver_is_const=*/true)) {
                            if (!ambig && alt->is_const_method) {
                                target = alt;
                            }
                        }
                    }
                    auto var_ref = make_node(IrKind::VarRef, n);
                    var_ref->var_ref = this_var_;
                    var_ref->type = this_var_->type;
                    auto out = make_node(IrKind::Call, n);
                    out->callee = target;
                    out->type = target->return_type;
                    out->children.push_back(to_rvalue(std::move(var_ref)));
                    lower_call_args(n, *out, /*this_arg=*/nullptr);
                    return out;
                }
            }
            auto out = make_node(IrKind::Call, n);
            out->callee = target;
            out->type = target->return_type;
            lower_call_args(n, *out, /*this_arg=*/nullptr);
            return out;
        }

        // Functional-cast / value-init through a builtin type:
        // `int(x)` → cast x to int. `int()` → zero-initialise int.
        // Surfaces in `allocator_traits::construct<int, int>` as
        // `*p = int(args_0)`, the cpplet-V1 stand-in for
        // placement-new of a builtin T.
        if (callee.kind == NodeKind::BuiltinType) {
            TypePtr target_type = lower_type(callee);
            if (target_type
                && n.children.size() >= 2
                && n.children[1]
                && n.children[1]->kind == NodeKind::ArgList) {
                const Node& args = *n.children[1];
                if (args.children.empty()) {
                    // Value-init: zero of target type.
                    if (target_type->kind == TypeKind::Float) {
                        auto z = make_node(IrKind::FloatConst, n);
                        z->float_value = 0.0;
                        z->type = target_type;
                        return z;
                    }
                    if (target_type->kind == TypeKind::Bool) {
                        auto z = make_node(IrKind::BoolConst, n);
                        z->bool_value = false;
                        z->type = target_type;
                        return z;
                    }
                    auto z = make_node(IrKind::IntConst, n);
                    z->int_value = 0;
                    z->type = target_type;
                    return z;
                }
                if (args.children.size() == 1 && args.children[0]) {
                    IrNodePtr inner =
                        to_rvalue(lower_expr(*args.children[0]));
                    if (!inner) {
                        return placeholder(n,
                            "functional-cast operand didn't lower");
                    }
                    const bool target_is_fp =
                        target_type->kind == TypeKind::Float;
                    const bool target_is_int =
                        target_type->kind == TypeKind::Int
                        || target_type->kind == TypeKind::Bool;
                    const bool inner_is_fp =
                        inner->type
                        && inner->type->kind == TypeKind::Float;
                    const bool inner_is_int =
                        inner->type
                        && (inner->type->kind == TypeKind::Int
                             || inner->type->kind == TypeKind::Bool);
                    if ((target_is_fp && inner_is_int)
                        || (target_is_int && inner_is_fp)) {
                        auto cv = make_node(IrKind::Convert, n);
                        cv->type = target_type;
                        cv->children.push_back(std::move(inner));
                        return cv;
                    }
                    inner->type = target_type;
                    return inner;
                }
            }
        }

        // Member call: callee is MemberAccess; punct_id is `.` or `->`.
        if (callee.kind == NodeKind::MemberAccess) {
            if (callee.children.size() < 2) {
                return placeholder(n, "member-call callee missing parts");
            }
            const Node& obj_ast = *callee.children[0];
            const Node& method_ast = *callee.children[1];
            const bool is_dtor_call = callee.is_destructor_name;
            // Pseudo-destructor call on a non-class receiver
            // (`p->~int()` after `T = int` substitution) — no
            // class scope exists, no dtor to invoke, the call is a
            // no-op per [expr.call]/5. Materialise an `IntConst(0)`
            // typed `void`; ExprStmt wrappers discard the value.
            if (is_dtor_call && !method_ast.resolved_decl) {
                auto noop = make_node(IrKind::IntConst, n);
                noop->int_value = 0;
                noop->type = module_->types.void_t();
                return noop;
            }
            if (!is_dtor_call && method_ast.kind != NodeKind::NameRef) {
                return placeholder(n, "member-call method not NameRef");
            }
            // `il.size()` / `il.begin()` / `il.end()` against a constexpr
            // `initializer_list` local that was substituted to its
            // brace-init list. The IL has no backing storage in the
            // interpreter, so we synthesize the answer from the
            // InitList's element count. `.begin()` and `.end()` return
            // a pointer at runtime, but inside a `static_assert` they
            // are only used as iterators against each other or to
            // index the list — neither requires a real pointer value,
            // and the matching subscript shortcut in
            // `lower_subscript_expr` reaches into the same InitList.
            if (obj_ast.kind == NodeKind::InitList) {
                if (method_ast.text == "size") {
                    auto out = make_node(IrKind::IntConst, n);
                    out->int_value = static_cast<std::int64_t>(
                        obj_ast.children.size());
                    out->type = module_->types.int_t(64, false);
                    return out;
                }
                if (method_ast.text == "begin"
                    || method_ast.text == "end") {
                    // No real pointer — synthesize a typed null. Used
                    // only by static_assert chains that compare two
                    // such "pointers" or pass them to other constexpr
                    // helpers that bottom out before dereferencing.
                    auto out = make_node(IrKind::IntConst, n);
                    out->int_value = (method_ast.text == "end")
                        ? static_cast<std::int64_t>(obj_ast.children.size())
                        : 0;
                    out->type = module_->types.int_t(64, false);
                    return out;
                }
            }
            IrNodePtr obj_ir = lower_expr(obj_ast);
            if (!obj_ir) return placeholder(n, "member-call obj didn't lower");
            if (callee.punct_id == PunctuatorId::Arrow) {
                auto deref = make_node(IrKind::UnaryOp, callee);
                deref->un_op = UnOp::Deref;
                if (obj_ir->type
                    && (obj_ir->type->kind == TypeKind::Pointer
                         || obj_ir->type->kind == TypeKind::Reference)
                    && obj_ir->type->pointee) {
                    deref->type = obj_ir->type->pointee;
                }
                obj_ir = to_rvalue(std::move(obj_ir));
                deref->children.push_back(std::move(obj_ir));
                obj_ir = std::move(deref);
            }
            Class* cls = class_of(*obj_ir);
            if (!cls) return placeholder(n, "member-call on non-class type");

            // Receiver const-ness from the source-level AST — IR
            // types don't carry cv, so we ask the source. The dot
            // form (`x.method()`) inspects `obj_ast` directly; the
            // arrow form (`p->method()`) maps to the pointee's
            // const-ness via the pointer-deref helper.
            const bool recv_is_const = (callee.punct_id == PunctuatorId::Arrow)
                ? ast_pointer_deref_is_const(obj_ast)
                : ast_receiver_is_const(obj_ast);
            // Member-template instances are stored on the class
            // with their full mangled name (e.g. `mul<int>`), so
            // looking them up by the source text (`mul`) misses.
            // Prefer the resolved_decl pinning when present —
            // `resolve_member_call` instantiated the template and
            // pinned the concrete spec onto the method NameRef.
            Function* method = nullptr;
            bool ambiguous = false;
            if (method_ast.resolved_decl
                && method_ast.resolved_decl->ast_node) {
                auto it = fn_ast_to_ir_.find(
                    method_ast.resolved_decl->ast_node);
                if (it != fn_ast_to_ir_.end()) {
                    method = it->second;
                }
            }
            if (!method) {
                // Pass the call's user-arg count so the picker
                // discriminates among same-name overloads on arity
                // (`compare(sv)` vs `compare(p, n, sv)`). Without
                // this, find_method matched by name alone and
                // returned whichever overload sorted last on the
                // class's method list — surfacing as a wrong-overload
                // dispatch (`a.compare(b)` evaluating the 3-arg body
                // with uninitialised params).
                int call_arg_count = -1;
                if (n.children.size() >= 2 && n.children[1]
                    && n.children[1]->kind == NodeKind::ArgList) {
                    call_arg_count = static_cast<int>(
                        n.children[1]->children.size());
                }
                method = find_method(cls, method_ast.text, ambiguous,
                                      recv_is_const, call_arg_count);
            }
            // Ambiguity tiebreak: when two same-name methods exist
            // at the same const-ness (e.g. `push_back(const T&)` +
            // `push_back(T&&)`), the resolver may pin
            // `method_ast.resolved_decl` on the PRIMARY template's
            // overload but the substituted instance's methods carry
            // a different `ast_node` — so `fn_ast_to_ir_` misses
            // and `find_method` reports the pair as ambiguous.
            // Lower the call's args here and rank each candidate by
            // its first user-param's ref kind (`&` vs `&&`) against
            // the arg's value category to pick the right
            // post-substitution method.
            if (ambiguous && n.children.size() >= 2 && n.children[1]
                && n.children[1]->kind == NodeKind::ArgList) {
                const Node& args_ast = *n.children[1];
                std::vector<Function*> hits;
                for (Function* m : cls->methods) {
                    if (m->name != method_ast.text) continue;
                    if (m->owning_class != cls) continue;
                    hits.push_back(m);
                }
                // Pre-lower each arg once so we can ask its IR type
                // for type-based discrimination (class vs pointer,
                // int vs pointer). The pre-lower is read-only — the
                // real call-args lowering further down still owns
                // emit-side state. Costs one extra IR walk per
                // ambiguous candidate set; worth it because the
                // alternative ("same arity, same const-ness, same
                // ref-kind binding") tiebreak loses the canonical
                // `(X) vs (const CharT*)` case in class-template
                // member overload sets — every `<string_view>`
                // method dispatches against its `(const CharT*)`
                // sibling otherwise.
                std::vector<TypePtr> arg_types;
                arg_types.reserve(args_ast.children.size());
                for (const auto& a : args_ast.children) {
                    if (!a) { arg_types.push_back(nullptr); continue; }
                    IrNodePtr lowered = lower_expr(*a);
                    arg_types.push_back(lowered ? lowered->type : nullptr);
                }
                auto types_structurally_match =
                    [](const Type* a, const Type* b) -> bool {
                    if (!a || !b) return false;
                    if (a->kind != b->kind) return false;
                    if (a->kind == TypeKind::Struct) {
                        return a->class_def == b->class_def;
                    }
                    if (a->kind == TypeKind::Int) {
                        return a->int_.bits == b->int_.bits
                               && a->int_.sgn == b->int_.sgn;
                    }
                    if (a->kind == TypeKind::Pointer
                        || a->kind == TypeKind::Reference) {
                        return a->pointee == b->pointee;
                    }
                    return a == b;
                };
                // Score each candidate against the AST args. Accept
                // candidates whose required-param count ≤ arg count ≤
                // total-param count — trailing default arguments fill
                // the gap. Mirrors find_method's arity_matches lambda
                // (derives required / total from the source AST
                // ParamList so trailing-defaulted slots count as
                // required when no `= …` is present, optional when
                // there is). Without the LOWER bound, a 5-arg
                // overload survives the 3-arg call alongside its
                // 3-arg sibling (both score the first 3 params
                // identically) and the tiebreak ambig's. Surfaces in
                // CB-31's `<string_view>::compare` overload set
                // (3-arg `compare(p, n, sv)` ambig'd by 5-arg
                // `compare(p, n, sv, p2, n2)`).
                auto candidate_arity_ok =
                    [&args_ast](Function* m) -> bool {
                    if (!m->ast_back) {
                        // No AST → trust m->params; skip lower bound.
                        const std::size_t user_pc = m->params.size() >= 1
                            ? m->params.size() - 1 : 0;
                        return user_pc >= args_ast.children.size();
                    }
                    const Node& fa = *m->ast_back;
                    const Node* pl = nullptr;
                    if ((fa.kind == NodeKind::FuncDef
                          || fa.kind == NodeKind::FuncDecl)
                        && fa.children.size() >= 3
                        && fa.children[2]
                        && fa.children[2]->kind == NodeKind::ParamList) {
                        pl = fa.children[2].get();
                    }
                    if (!pl) {
                        const std::size_t user_pc = m->params.size() >= 1
                            ? m->params.size() - 1 : 0;
                        return user_pc >= args_ast.children.size();
                    }
                    std::size_t total = 0;
                    std::size_t required = 0;
                    for (const auto& pd : pl->children) {
                        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                        ++total;
                        const bool has_default = pd->children.size() >= 3
                                                  && pd->children[2];
                        if (!has_default) ++required;
                    }
                    return args_ast.children.size() >= required
                           && args_ast.children.size() <= total;
                };

                Function* best = nullptr;
                int best_score = -1;
                bool best_ambig = false;
                for (Function* m : hits) {
                    if (!candidate_arity_ok(m)) continue;
                    const std::size_t user_param_count = m->params.size() >= 1
                        ? m->params.size() - 1 : 0;
                    if (user_param_count < args_ast.children.size()) continue;
                    int sum = 0;
                    bool reject = false;
                    for (std::size_t i = 0; i < args_ast.children.size(); ++i) {
                        const Node* a = args_ast.children[i].get();
                        if (!a) { reject = true; break; }
                        const bool arg_is_lvalue =
                            (a->kind == NodeKind::NameRef
                              || a->kind == NodeKind::MemberAccess
                              || a->kind == NodeKind::SubscriptExpr
                              || a->kind == NodeKind::ThisExpr);
                        const Variable* pv = m->params[i + 1].get();
                        bool param_is_rref = false;
                        if (pv && pv->ast_back
                            && !pv->ast_back->children.empty()
                            && pv->ast_back->children[0]) {
                            const Node* pty = pv->ast_back->children[0].get();
                            if (pty && pty->kind == NodeKind::ReferenceType
                                && pty->punct_id == PunctuatorId::LogicalAnd) {
                                param_is_rref = true;
                            }
                        }
                        // `T&&` doesn't bind to lvalue arg.
                        if (param_is_rref && arg_is_lvalue) {
                            reject = true; break;
                        }
                        // Prefer matching value-category.
                        if (!param_is_rref && arg_is_lvalue) sum += 10;
                        else if (param_is_rref && !arg_is_lvalue) sum += 10;
                        else sum += 5;
                        // Type-shape compatibility. Exact struct or
                        // int match scores big; class-or-scalar arg
                        // against a pointer param scores a hard
                        // penalty (overwhelmingly a different
                        // overload's win condition). References to
                        // the same pointee count as exact.
                        const Type* at = arg_types[i];
                        const Type* pt = pv ? pv->type : nullptr;
                        const Type* pt_peeled = pt;
                        if (pt_peeled
                            && pt_peeled->kind == TypeKind::Reference
                            && pt_peeled->pointee) {
                            pt_peeled = pt_peeled->pointee;
                        }
                        if (at && pt_peeled) {
                            if (types_structurally_match(at, pt_peeled)) {
                                sum += 40;
                            } else if (at->kind == pt_peeled->kind
                                       && (at->kind == TypeKind::Int
                                            || at->kind == TypeKind::Float
                                            || at->kind == TypeKind::Bool)) {
                                // Same-kind scalar conversion (e.g.
                                // `int` literal vs `char` / `unsigned
                                // long` param). Implicit conversion
                                // exists; score positive but lower
                                // than exact match so an exact match
                                // still wins. Without this tier,
                                // `find('h')` (arg int) ties between
                                // `find(CharT)` (param Int char) and
                                // `find(basic_string_view)` (param
                                // Struct, no conversion path) since
                                // both scored 0 — and the call became
                                // an "ambiguous member" diagnostic.
                                sum += 15;
                            } else if ((at->kind == TypeKind::Struct
                                         || at->kind == TypeKind::Int
                                         || at->kind == TypeKind::Float
                                         || at->kind == TypeKind::Bool)
                                       && pt_peeled->kind
                                              == TypeKind::Pointer) {
                                sum -= 20;
                            } else if (at->kind == TypeKind::Pointer
                                       && pt_peeled->kind != TypeKind::Pointer) {
                                sum -= 20;
                            } else if (at->kind == TypeKind::Struct
                                       && pt_peeled->kind != TypeKind::Struct) {
                                // Struct arg against scalar / pointer
                                // param has no implicit conversion;
                                // penalise so a struct-typed sibling
                                // wins outright.
                                sum -= 20;
                            } else if ((at->kind == TypeKind::Int
                                         || at->kind == TypeKind::Float
                                         || at->kind == TypeKind::Bool)
                                       && pt_peeled->kind == TypeKind::Struct) {
                                // Scalar arg against Struct param —
                                // no conversion. Penalise so a
                                // matching-kind sibling wins.
                                sum -= 20;
                            }
                        }
                    }
                    if (reject) continue;
                    if (sum > best_score) {
                        best = m; best_score = sum; best_ambig = false;
                    } else if (sum == best_score) {
                        best_ambig = true;
                    }
                }
                if (best && !best_ambig) {
                    method = best;
                    ambiguous = false;
                }
            }
            if (ambiguous) {
                emit_ambiguous_member(n, *cls, method_ast.text);
                return placeholder(n, "ambiguous member call");
            }
            if (!method) return placeholder(n, "method not found");

            // A prvalue receiver (`make().foo()`) needs an addressable
            // identity for the synthesized `this` arg. Materialise it
            // first; the temp's dtor fires at scope exit.
            obj_ir = materialize_if_class_prvalue(std::move(obj_ir), n);

            // With the nested-subobject layout, an inherited method
            // expects `this` to point at its OWNING class's subobject
            // inside the derived storage. Compute the path from `cls`
            // to the owning class and chain FieldAccess nodes onto
            // `obj_ir` before taking its address.
            Class* owning = method->owning_class
                                 ? method->owning_class : cls;
            TypePtr addr_pointee = module_->types.struct_of(owning);
            if (owning != cls) {
                std::vector<std::size_t> sub_path;
                bool sub_ambig = false;
                if (path_to_subobject(cls, owning, sub_path, sub_ambig)
                    && !sub_path.empty()) {
                    obj_ir = build_field_chain(std::move(obj_ir), cls,
                                                sub_path,
                                                /*subobj_after_first=*/true,
                                                callee);
                }
            }

            // Synthesise `this` argument as `AddrOf(obj)`. The object
            // must be an lvalue for AddrOf to make sense — in idiomatic
            // C++ `obj.m()` always has an lvalue receiver here.
            auto addr = make_node(IrKind::UnaryOp, callee);
            addr->un_op = UnOp::AddrOf;
            addr->type = module_->types.pointer_to(addr_pointee);
            addr->children.push_back(std::move(obj_ir));

            // Virtual methods dispatch at runtime: emit VirtualCall.
            // The static `method` ride-alongs only for return-type +
            // method-name; the interpreter walks the receiver's
            // dynamic class to pick the actual override. We also stash
            // the vtable slot (computed against the static receiver
            // class) so single-inheritance dispatches O(1) instead of
            // walking the method list by name.
            const IrKind call_kind = method->is_virtual
                ? IrKind::VirtualCall
                : IrKind::Call;
            auto out = make_node(call_kind, n);
            out->callee = method;
            out->type = method->return_type;
            if (call_kind == IrKind::VirtualCall) {
                // Find the slot occupied by `method` in the receiver's
                // static-class vtable. Fall back to method's owning-
                // class slot if the receiver's vtable doesn't carry
                // it (shouldn't happen for well-formed code).
                int slot = -1;
                for (std::size_t i = 0; i < cls->vtable.size(); ++i) {
                    if (matches_override(cls->vtable[i], method)) {
                        slot = static_cast<int>(i);
                        break;
                    }
                }
                if (slot < 0) slot = method->vtable_slot;
                if (slot >= 0) {
                    out->field_index = static_cast<std::uint32_t>(slot);
                }
            }
            out->children.push_back(std::move(addr));
            lower_call_args(n, *out, /*this_arg already added*/ nullptr);
            return out;
        }

        // Prvalue-callable dispatch: `T{args}(call-args)` /
        // `make_obj()(call-args)` where the callee is a CallExpr
        // producing a class-typed prvalue with `operator()`. Lower
        // the inner CallExpr (yields the prvalue), materialise it
        // to a temp so it has addressable storage, then synthesise
        // the implicit-`this` member call against the temp.
        if (callee.kind == NodeKind::CallExpr) {
            IrNodePtr recv_ir = lower_expr(callee);
            if (recv_ir && recv_ir->type
                && recv_ir->type->kind == TypeKind::Struct
                && recv_ir->type->class_def) {
                Class* cls = recv_ir->type->class_def;
                bool ambiguous = false;
                int op_arg_count = -1;
                if (n.children.size() >= 2 && n.children[1]
                    && n.children[1]->kind == NodeKind::ArgList) {
                    op_arg_count = static_cast<int>(
                        n.children[1]->children.size());
                }
                Function* method = find_method(cls,
                                                std::string_view("operator()"),
                                                ambiguous,
                                                /*receiver_is_const=*/false,
                                                op_arg_count);
                if (method) {
                    recv_ir = materialize_if_class_prvalue(std::move(recv_ir), n);
                    auto this_addr = make_node(IrKind::UnaryOp, n);
                    this_addr->un_op = UnOp::AddrOf;
                    this_addr->type =
                        module_->types.pointer_to(recv_ir->type);
                    this_addr->children.push_back(std::move(recv_ir));
                    auto out = make_node(IrKind::Call, n);
                    out->callee = method;
                    out->type = method->return_type;
                    out->children.push_back(std::move(this_addr));
                    lower_call_args(n, *out, /*this_arg=*/nullptr);
                    return out;
                }
            }
        }

        return placeholder(n, "call callee shape not yet lowered");
    }

    void lower_call_args(const Node& call_ast, IrNode& call_out,
                          IrNodePtr /*this_arg*/) {
        if (call_ast.children.size() < 2) return;
        const Node& args = *call_ast.children[1];
        if (args.kind != NodeKind::ArgList) return;
        // For reference-typed parameters, pass the argument as a
        // `Value*` binding (AddrOf of the lvalue) so the callee shares
        // storage with the caller. Non-reference params keep the
        // existing rvalue-decay behaviour. Member calls have already
        // pushed `this` into `call_out.children`; the offset accounts
        // for that.
        const Function* callee = call_out.callee;
        const std::size_t param_base = call_out.children.size();
        std::size_t i = 0;
        for (const auto& a : args.children) {
            if (!a) continue;
            const std::size_t pidx = param_base + i;
            TypePtr ref_type = nullptr;
            if (callee && pidx < callee->params.size()) {
                const Variable* p = callee->params[pidx].get();
                if (p && p->type
                    && p->type->kind == TypeKind::Reference) {
                    ref_type = p->type;
                }
            }
            // CB-47 call-site form: a brace-init arg `f({1, 2, 3})`
            // targeting an `initializer_list<E>` parameter expands
            // to a hidden IL local set up just before the call, with
            // the local's lvalue passed as the actual arg. The shape
            // mirrors the var-decl form's `build_il_var_init_block`
            // — same backing-array + struct-init sequence — wrapped
            // in an `ExprBlock` so the call's child slot resolves to
            // a value while the setup stmts run as part of the
            // surrounding expression. Single-element `f({x})` shares
            // the path because [over.match.list] still prefers the
            // IL ctor and the IL backing array must hold the lone
            // element.
            if (a->kind == NodeKind::InitList
                && callee && pidx < callee->params.size()) {
                const Variable* p = callee->params[pidx].get();
                TypePtr param_t = p ? p->type : nullptr;
                if (param_t && param_t->kind == TypeKind::Reference
                    && param_t->pointee) {
                    param_t = param_t->pointee;
                }
                if (param_t && param_t->kind == TypeKind::Struct
                    && param_t->class_def
                    && param_t->class_def->name.size() >= 17
                    && param_t->class_def->name.substr(0, 17)
                           == "initializer_list<") {
                    if (auto eb = build_il_call_arg_block(
                            *a, param_t)) {
                        if (ref_type) {
                            call_out.children.push_back(
                                bind_ref(std::move(eb), ref_type, *a));
                        } else {
                            call_out.children.push_back(
                                to_rvalue(std::move(eb)));
                        }
                        ++i;
                        continue;
                    }
                }
            }
            auto lowered = lower_expr(*a);
            // Captureless lambda → function-pointer conversion at
            // the argument site. Mirrors the same conversion in
            // `lower_var_decl`: when the param wants a
            // `Pointer(Function)` and the arg is a closure lvalue
            // with no fields, emit the closure's `operator()` as a
            // FuncAddr instead of the struct value. Indirect-call
            // dispatch then routes args directly to the body.
            TypePtr param_ptr_type = nullptr;
            if (callee && pidx < callee->params.size()) {
                const Variable* p = callee->params[pidx].get();
                if (p && p->type
                    && p->type->kind == TypeKind::Pointer
                    && p->type->pointee
                    && p->type->pointee->kind == TypeKind::Function) {
                    param_ptr_type = p->type;
                }
            }
            if (param_ptr_type && lowered && lowered->type
                && lowered->type->kind == TypeKind::Struct
                && lowered->type->class_def
                && lowered->type->class_def->fields.empty()
                && (lowered->kind == IrKind::VarRef
                     || lowered->kind == IrKind::Construct)) {
                Class* cls = lowered->type->class_def;
                bool ambig = false;
                Function* method = find_method(
                    cls, std::string_view("operator()"),
                    ambig, /*receiver_is_const=*/false);
                if (method) {
                    auto out_addr = make_node(IrKind::FuncAddr, *a);
                    out_addr->callee = method;
                    out_addr->type = param_ptr_type;
                    call_out.children.push_back(std::move(out_addr));
                    ++i;
                    continue;
                }
            }
            if (ref_type) {
                call_out.children.push_back(
                    bind_ref(std::move(lowered), ref_type, *a));
            } else {
                call_out.children.push_back(to_rvalue(std::move(lowered)));
            }
            ++i;
        }
        // Fill in trailing default arguments: the picker has already
        // accepted this candidate with `n_args < pc` because every
        // missing param carries a default initializer. Find each
        // missing param's ParamDecl in the callee's AST and lower its
        // init slot in place. Without this the IR Call would be
        // under-arity and bind a stale slot inside the callee frame.
        if (!callee || !callee->ast_back) return;
        const Node& fn_ast = *callee->ast_back;
        if (fn_ast.kind != NodeKind::FuncDef
            && fn_ast.kind != NodeKind::FuncDecl) return;
        if (fn_ast.children.size() < 3) return;
        const Node& pl = *fn_ast.children[2];
        if (pl.kind != NodeKind::ParamList) return;
        std::vector<const Node*> param_decls;
        for (const auto& c : pl.children) {
            if (c && c->kind == NodeKind::ParamDecl) {
                param_decls.push_back(c.get());
            }
        }
        const std::size_t supplied = i;
        for (std::size_t k = supplied; k < param_decls.size(); ++k) {
            const Node* pd = param_decls[k];
            if (!pd || pd->children.size() < 3 || !pd->children[2]) return;
            const Node& init_ast = *pd->children[2];
            const std::size_t pidx = param_base + k;
            TypePtr ref_type = nullptr;
            if (pidx < callee->params.size()) {
                const Variable* p = callee->params[pidx].get();
                if (p && p->type
                    && p->type->kind == TypeKind::Reference) {
                    ref_type = p->type;
                }
            }
            auto lowered = lower_expr(init_ast);
            if (!lowered) return;
            if (ref_type) {
                call_out.children.push_back(
                    bind_ref(std::move(lowered), ref_type, init_ast));
            } else {
                call_out.children.push_back(to_rvalue(std::move(lowered)));
            }
        }
    }

    // =========================================================================
    // Helpers
    // =========================================================================

    IrNodePtr make_node(IrKind k, const Node& src) {
        auto n = std::make_unique<IrNode>();
        n->kind = k;
        n->start_loc = src.start_loc;
        n->ast_back = &src;
        return n;
    }

    IrNodePtr placeholder(const Node& src, std::string_view reason) {
        auto n = make_node(IrKind::Placeholder, src);
        n->placeholder_reason = st_.intern(std::string(reason));
        return n;
    }

    // Wrap `expr` in a `Convert` node when the target storage type
    // (`target_t`) is a non-bool integral and the expression's
    // payload is `Bool`. Mirrors [conv.prom]/6 — `bool` promotes to
    // `int` with `false → 0`, `true → 1`. Without the wrap, the
    // interp's `Assign` / `Return` would shove the bool payload into
    // an int slot and subsequent reads would see 0 regardless of
    // the source value (CB-37). Symmetric int → bool also runs
    // through here so `bool b = 5;` lands as `true`.
    IrNodePtr promote_integral_if_needed(TypePtr target_t, IrNodePtr expr, const Node& src) {
        if (!expr || !target_t || !expr->type) return expr;
        const bool target_is_bool = target_t->kind == TypeKind::Bool;
        const bool target_is_int = target_t->kind == TypeKind::Int;
        const bool expr_is_bool = expr->type->kind == TypeKind::Bool;
        const bool expr_is_int = expr->type->kind == TypeKind::Int;
        if ((target_is_int && expr_is_bool)
            || (target_is_bool && expr_is_int)) {
            auto cv = make_node(IrKind::Convert, src);
            cv->type = target_t;
            cv->children.push_back(std::move(expr));
            return cv;
        }
        return expr;
    }

    IrNodePtr to_rvalue(IrNodePtr expr) {
        if (!expr) return expr;
        // Reference-returning calls behave as lvalues — the returned
        // payload is a `Value*` pointing at the bound storage, and the
        // tree-interp's `place_of(Call)` path auto-derefs to the
        // referent. Without wrapping in LValueToRValue here, an `int v
        // = a1[0]` where `operator[]` returns `T&` would store the
        // raw `Value*` into `v`'s int-typed slot.
        const bool is_ref_call = (expr->kind == IrKind::Call
                                   || expr->kind == IrKind::VirtualCall)
                                  && expr->type
                                  && expr->type->kind == TypeKind::Reference;
        const bool is_lv = is_lvalue_kind(expr->kind)
                              || (expr->kind == IrKind::UnaryOp
                                   && expr->un_op == UnOp::Deref)
                              || is_ref_call;
        if (!is_lv) return expr;
        // Array-to-pointer decay: an array lvalue used in an
        // rvalue context becomes a pointer to its first element
        // (`T[N]` → `T*` per [conv.array]). We emit `&arr[0]`
        // explicitly so the existing Subscript / AddrOf paths cover
        // every downstream interpretation. `sizeof(arr)` would
        // need a separate non-decaying read path, which we don't
        // model yet.
        if (expr->type && expr->type->kind == TypeKind::Array) {
            return decay_array_to_pointer(std::move(expr));
        }
        auto wrap = std::make_unique<IrNode>();
        wrap->kind = IrKind::LValueToRValue;
        wrap->start_loc = expr->start_loc;
        wrap->ast_back = expr->ast_back;
        wrap->type = expr->type;
        wrap->children.push_back(std::move(expr));
        return wrap;
    }

    IrNodePtr decay_array_to_pointer(IrNodePtr arr_lvalue) {
        TypePtr elem = arr_lvalue->type->array.elem;
        if (!elem) return arr_lvalue;
        const Node* src = arr_lvalue->ast_back;
        auto fake_src_holder = (const Node*)nullptr;
        if (!src) src = fake_src_holder;
        // make_node demands a Node&; reuse the array lvalue's
        // source location when present, else fall back to a
        // best-effort default by reusing the existing node's loc.
        SourceLocation loc = arr_lvalue->start_loc;

        auto zero = std::make_unique<IrNode>();
        zero->kind = IrKind::IntConst;
        zero->int_value = 0;
        zero->type = module_->types.int_t(32, true);
        zero->start_loc = loc;
        zero->ast_back = src;

        auto sub = std::make_unique<IrNode>();
        sub->kind = IrKind::Subscript;
        sub->type = elem;
        sub->start_loc = loc;
        sub->ast_back = src;
        sub->children.push_back(std::move(arr_lvalue));
        sub->children.push_back(std::move(zero));

        auto addr = std::make_unique<IrNode>();
        addr->kind = IrKind::UnaryOp;
        addr->un_op = UnOp::AddrOf;
        addr->type = module_->types.pointer_to(elem);
        addr->start_loc = loc;
        addr->ast_back = src;
        addr->children.push_back(std::move(sub));
        return addr;
    }

    // Reference binding: produce the `Value*` the reference cell will
    // store. If the source is an lvalue, take its address. If the
    // source is a prvalue, materialise it into a hidden temp (so
    // `T&& r = expr;` / `const T& r = expr;` give the reference real
    // storage to bind to). If the source is already a reference-
    // typed rvalue (e.g. a call returning `T&`), keep it — the
    // payload is already `Value*`.
    IrNodePtr bind_ref(IrNodePtr expr, TypePtr ref_type, const Node& src) {
        if (!expr) return expr;
        const bool is_lv = is_lvalue_kind(expr->kind)
                              || (expr->kind == IrKind::UnaryOp
                                   && expr->un_op == UnOp::Deref);
        if (is_lv) {
            auto addr = make_node(IrKind::UnaryOp, src);
            addr->un_op = UnOp::AddrOf;
            addr->type = ref_type;
            addr->children.push_back(std::move(expr));
            return addr;
        }
        // Reference-valued rvalue (e.g. Call returning `T&`) carries
        // a `Value*` payload already — bind it directly.
        if (expr->type
            && expr->type->kind == TypeKind::Reference) {
            return expr;
        }
        // Prvalue of an addressable type — materialise it.
        TypePtr underlying = ref_type ? ref_type->pointee : expr->type;
        if (!underlying) return expr;  // nothing to bind to, fall through
        auto mat = make_materialize(std::move(expr), underlying, src);
        auto addr = make_node(IrKind::UnaryOp, src);
        addr->un_op = UnOp::AddrOf;
        addr->type = ref_type;
        addr->children.push_back(std::move(mat));
        return addr;
    }

    // If `expr` is a class-typed prvalue (not already an lvalue and
    // not already a Materialize / Deref-via-pointer), wrap it in a
    // Materialize so it has an addressable identity. Non-class
    // prvalues fall through unchanged — int prvalues are fine to
    // store in a Value with primitive payload, and they aren't used
    // as the receiver of member access in C++.
    IrNodePtr materialize_if_class_prvalue(IrNodePtr expr, const Node& src) {
        if (!expr || !expr->type) return expr;
        if (expr->type->kind != TypeKind::Struct) return expr;
        if (is_lvalue_kind(expr->kind)) return expr;
        if (expr->kind == IrKind::UnaryOp
            && expr->un_op == UnOp::Deref) return expr;
        TypePtr underlying = expr->type;
        return make_materialize(std::move(expr), underlying, src);
    }

    // Build a `Materialize(rvalue)` node backed by a freshly-
    // allocated temp Variable in the current function's locals.
    // Class-typed temps are registered with `block_locals_` so the
    // scope-exit cleanup tail emits their dtor in the usual reverse
    // order. The temp's lifetime extends until the end of the
    // enclosing block — slightly longer than the standard
    // full-expression rule, but the difference only matters when a
    // reference is bound to the temp (in which case the standard
    // already extends the lifetime to match the reference), so this
    // covers the cases that actually matter for V1.
    IrNodePtr make_materialize(IrNodePtr rvalue, TypePtr underlying,
                               const Node& src) {
        if (!current_fn_ || !rvalue || !underlying) return rvalue;
        auto var = std::make_unique<Variable>();
        std::string nm = "__tmp_";
        nm.append(std::to_string(temp_counter_++));
        var->name = st_.intern(nm);
        var->type = underlying;
        var->start_loc = src.start_loc;
        var->ast_back = &src;
        Variable* var_ptr = var.get();
        current_fn_->locals.push_back(std::move(var));

        if (underlying->kind == TypeKind::Struct
            && underlying->class_def
            && !block_locals_.empty()) {
            block_locals_.back().push_back(var_ptr);
        }

        auto mat = make_node(IrKind::Materialize, src);
        mat->var_ref = var_ptr;
        mat->type = underlying;
        mat->children.push_back(std::move(rvalue));
        return mat;
    }

    static bool map_bin_op(PunctuatorId p, BinOp& out) {
        switch (p) {
            case PunctuatorId::Plus:           out = BinOp::Add; return true;
            case PunctuatorId::Minus:          out = BinOp::Sub; return true;
            case PunctuatorId::Star:           out = BinOp::Mul; return true;
            case PunctuatorId::Slash:          out = BinOp::Div; return true;
            case PunctuatorId::Percent:        out = BinOp::Mod; return true;
            case PunctuatorId::Less:           out = BinOp::Lt; return true;
            case PunctuatorId::LessEqual:      out = BinOp::Le; return true;
            case PunctuatorId::Greater:        out = BinOp::Gt; return true;
            case PunctuatorId::GreaterEqual:   out = BinOp::Ge; return true;
            case PunctuatorId::Equal:          out = BinOp::Eq; return true;
            case PunctuatorId::NotEqual:       out = BinOp::Ne; return true;
            case PunctuatorId::LogicalAnd:     out = BinOp::LogicalAnd; return true;
            case PunctuatorId::LogicalOr:      out = BinOp::LogicalOr; return true;
            case PunctuatorId::Amp:            out = BinOp::BitAnd; return true;
            case PunctuatorId::Pipe:           out = BinOp::BitOr; return true;
            case PunctuatorId::Caret:          out = BinOp::BitXor; return true;
            case PunctuatorId::LeftShift:      out = BinOp::BitShl; return true;
            case PunctuatorId::RightShift:     out = BinOp::BitShr; return true;
            default: return false;
        }
    }

    static bool map_un_op(PunctuatorId p, bool postfix, UnOp& out) {
        switch (p) {
            case PunctuatorId::Minus:      out = UnOp::Neg; return true;
            case PunctuatorId::LogicalNot: out = UnOp::LogicalNot; return true;
            case PunctuatorId::Tilde:      out = UnOp::BitNot; return true;
            case PunctuatorId::Amp:        out = UnOp::AddrOf; return true;
            case PunctuatorId::Star:       out = UnOp::Deref; return true;
            case PunctuatorId::PlusPlus:
                out = postfix ? UnOp::PostInc : UnOp::PreInc; return true;
            case PunctuatorId::MinusMinus:
                out = postfix ? UnOp::PostDec : UnOp::PreDec; return true;
            default: return false;
        }
    }

    // =========================================================================
    // State
    // =========================================================================

    SymbolTable& st_;
    Diagnostics& diag_;
    InstanceRegistry& reg_;
    std::unique_ptr<Module> module_;

    Function* current_fn_ = nullptr;
    Class*    current_class_ = nullptr;
    Variable* this_var_ = nullptr;
    Scope*    current_scope_ = nullptr;

    std::unordered_map<const Node*, Variable*>  param_decl_map_;
    std::unordered_map<const Node*, Function*>  fn_ast_to_ir_;
    std::unordered_map<const Node*, Class*>     class_ast_to_ir_;
    std::unordered_map<const Declaration*, Variable*> var_map_;
    // Namespace-scope variables (`std::cout` etc.). Keyed by the
    // Declaration so qualified-name / name-ref lookups can find the
    // associated `GlobalVar` and emit `IrKind::GlobalRef`. The
    // GlobalVar itself lives in `module_->globals`.
    std::unordered_map<const Declaration*, GlobalVar*> global_var_map_;

    struct BodyJob {
        Function* fn;
        const Node* fn_ast;
        Class* owning;
    };
    std::vector<BodyJob> pending_bodies_;

    // Per-Block stacks of destructible locals — one frame per
    // enclosing block being lowered. `lower_block` pushes an empty
    // frame on entry, pops on exit and appends scope-exit dtor calls.
    // `lower_var_decl` registers class-typed locals into the topmost
    // frame. `lower_return` walks the whole stack innermost-first to
    // emit dtor calls for every live local before the actual return.
    std::vector<std::vector<Variable*>> block_locals_;

    // Bumped each time `make_materialize` synthesises a temp Variable.
    // Per-function counter so temp names like `__tmp_3` are unique
    // within a function; collisions across functions are fine since
    // names are diagnostic-only at this point.
    std::size_t temp_counter_ = 0;
};

}  // namespace

std::unique_ptr<Module> lower_to_ir(const Node& root,
                                     SymbolTable& st,
                                     Diagnostics& diag,
                                     InstanceRegistry& reg) {
    Lowerer L(st, diag, reg);
    return L.lower(root);
}

}  // namespace ir
