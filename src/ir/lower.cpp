#include "ir/lower.h"

#include "diagnostics/diagnostics.h"
#include "ir/ir.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstdint>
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

bool is_lvalue_kind(IrKind k) {
    switch (k) {
        case IrKind::VarRef:
        case IrKind::GlobalRef:
        case IrKind::FieldAccess:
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
            if (inst && !inst->pruned && inst->tree) {
                collect_functions(*inst->tree);
            }
        }
        flatten_class_methods();   // inherits methods from bases — must
                                   // run AFTER collect_functions
        build_vtables();           // depends on every class's methods
                                   // being known and on `is_virtual`
                                   // already propagated to Function
        lower_bodies();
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
            // recorded once (the most-derived class controls layout of
            // shared virtual bases — see [class.mi]).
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

            // Step 2: build the non-virtual portion. Direct virtual
            // bases contribute nothing here — their fields live in the
            // shared portion below. Direct non-virtual bases contribute
            // their own non-virtual portion.
            for (std::size_t i = 0; i < cls->bases.size(); ++i) {
                Class* base = cls->bases[i];
                if (!base) continue;
                if (cls->base_is_virtual[i]) continue;
                for (std::size_t k = 0; k < base->nv_fields.size(); ++k) {
                    cls->nv_fields.push_back(base->nv_fields[k]);
                    cls->nv_field_origin.push_back(base->nv_field_origin[k]);
                }
            }
            const Node* body = find_classbody(*cls->ast_back);
            if (body) {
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
                    }
                }
            }

            // Step 3: assemble the most-derived layout — shared virtual
            // subobjects first (each contributes its OWN non-virtual
            // portion exactly once), then this class's nv portion.
            for (Class* v : cls->virtual_subobjects) {
                for (std::size_t k = 0; k < v->nv_fields.size(); ++k) {
                    cls->fields.push_back(v->nv_fields[k]);
                    cls->field_origin.push_back(v->nv_field_origin[k]);
                }
            }
            for (std::size_t k = 0; k < cls->nv_fields.size(); ++k) {
                cls->fields.push_back(cls->nv_fields[k]);
                cls->field_origin.push_back(cls->nv_field_origin[k]);
            }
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
                                collect_one_function(*w, cls, mods);
                            } else if (w->kind == NodeKind::DtorDef
                                       || w->kind == NodeKind::DtorDecl) {
                                collect_one_destructor(*w, cls, mods);
                            }
                        }
                    } else if (c->kind == NodeKind::FuncDef
                               || c->kind == NodeKind::FuncDecl) {
                        collect_one_function(*c, cls, {});
                    } else if (c->kind == NodeKind::DtorDef
                               || c->kind == NodeKind::DtorDecl) {
                        collect_one_destructor(*c, cls, {});
                    }
                }
                return;
            }
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
                collect_one_function(n, nullptr, {});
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
        if (name_n.kind != NodeKind::NameRef) return;   // operators / qual: defer

        auto fn = std::make_unique<Function>();
        fn->name = name_n.text;
        fn->return_type = lower_type(*fn_ast.children[0]);
        fn->is_constexpr = mods.is_constexpr;
        fn->is_consteval = mods.is_consteval;
        fn->is_inline    = mods.is_inline;
        fn->is_virtual   = mods.is_virtual;
        fn->start_loc = fn_ast.start_loc;
        fn->ast_back = &fn_ast;
        fn->owning_class = owning;

        // Methods get a synthetic `this` first parameter of type
        // `Pointer(Struct(C))`. The body lowering wires it up so
        // unqualified field references desugar into FieldAccess on
        // Deref(VarRef(this)).
        if (owning) {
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
                if (pd.children.size() < 2) continue;
                auto v = std::make_unique<Variable>();
                v->name = pd.children[1]->text;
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
    }

    // Destructors don't go through ParamList — `DtorDef` is
    // `(NameRef, Block)`, `DtorDecl` is `(NameRef)`. We synthesise a
    // void-returning Function with the implicit `this` parameter and
    // mark `is_destructor` so override matching can pair `~Base` with
    // `~Derived` despite their differing names. No invocation site
    // exists yet (RAII is Phase 5+); this purely wires the vtable
    // annotation for `virtual ~T()`.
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
        // No body lowering scheduled: even when DtorDef carries a
        // Block, the interpreter has no destructor-call sites today.
        // Once RAII lands, push to `pending_bodies_` like methods do.
        owning->methods.push_back(fn.get());
        module_->functions.push_back(std::move(fn));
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
        for (const auto& job : pending_bodies_) {
            current_fn_ = job.fn;
            current_class_ = job.owning;
            // The first synthetic param is `this` when owning_class is set.
            this_var_ = (job.owning && !job.fn->params.empty())
                            ? job.fn->params.front().get()
                            : nullptr;
            var_map_.clear();

            const Node& fn_ast = *job.fn_ast;
            if (fn_ast.kind != NodeKind::FuncDef) continue;   // decl-only
            if (fn_ast.children.size() < 4) continue;

            seed_param_var_map(*job.fn, fn_ast);
            current_scope_ = st_.scope_for(&fn_ast);
            job.fn->body = lower_stmt(*fn_ast.children[3]);
        }
    }

    void seed_param_var_map(Function& fn, const Node& fn_ast) {
        const Node& params_n = *fn_ast.children[2];
        // Skip synth `this` (param 0 for methods).
        const std::size_t fn_param_offset = (fn.owning_class ? 1 : 0);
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

    TypePtr lower_type(const Node& t) {
        auto& a = module_->types;
        switch (t.kind) {
            case NodeKind::BuiltinType:
                switch (t.keyword_id) {
                    case KeywordId::Void:   return a.void_t();
                    case KeywordId::Bool:   return a.bool_t();
                    case KeywordId::Int:    return a.int_t(32, true);
                    case KeywordId::Char:   return a.int_t(8, true);
                    case KeywordId::Float:  return a.float_t(32);
                    case KeywordId::Double: return a.float_t(64);
                    default:                return nullptr;
                }
            case NodeKind::PointerType:
                return t.children.empty()
                    ? nullptr
                    : a.pointer_to(lower_type(*t.children[0]));
            case NodeKind::ReferenceType:
                return t.children.empty()
                    ? nullptr
                    : a.reference_to(lower_type(*t.children[0]));
            case NodeKind::QualifiedType:
                // Phase 5: peel qualifiers — we don't model cv on
                // types at the IR level yet.
                return t.children.empty()
                    ? nullptr
                    : lower_type(*t.children[0]);
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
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
                return nullptr;
            }
            default:
                return nullptr;
        }
    }

    // Build a canonical "Name<arg, arg, …>" string for a TemplateId
    // whose args have already been folded to literals (or NameRef
    // type-name leaves). Returns false on a shape we don't recognise.
    bool canonicalize_template_id(const Node& tid, std::string& out) {
        if (tid.children.size() < 2) return false;
        const Node& head = *tid.children[0];
        if (head.kind == NodeKind::NameRef) {
            out.append(head.text.data(), head.text.size());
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
            case NodeKind::TemplateId:
                return canonicalize_template_id(a, out);
            default:
                return false;
        }
    }

    const Declaration* resolve_class_decl(const Node& name) {
        std::vector<std::string_view> path;
        if (name.kind == NodeKind::NameRef) {
            path.push_back(name.text);
        } else if (name.kind == NodeKind::QualifiedName) {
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
        for (const Declaration* d : res.candidates) {
            if (d->kind == DeclKind::Type
                && d->ast_node
                && d->ast_node->kind == NodeKind::ClassDecl) {
                return d;
            }
        }
        return nullptr;
    }

    // =========================================================================
    // Statement / expression lowering
    // =========================================================================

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
            case NodeKind::ExprStmt:     out = lower_expr_stmt(n); break;
            case NodeKind::VarDecl:      out = lower_var_decl(n); break;
            default:
                out = placeholder(n, "unsupported statement kind");
                break;
        }
        current_scope_ = saved;
        return out;
    }

    IrNodePtr lower_block(const Node& n) {
        auto out = make_node(IrKind::Block, n);
        for (const auto& c : n.children) {
            if (c) out->children.push_back(lower_stmt(*c));
        }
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
        auto out = make_node(IrKind::For, n);
        out->children.push_back(lower_for_init(*n.children[0]));
        const Node& cond_ast = *n.children[1];
        const Node* cond_expr = &cond_ast;
        if (cond_ast.kind == NodeKind::ExprStmt && !cond_ast.children.empty()) {
            cond_expr = cond_ast.children[0].get();
        }
        out->children.push_back(to_rvalue(lower_expr(*cond_expr)));
        out->children.push_back(to_rvalue(lower_expr(*n.children[2])));
        out->children.push_back(lower_stmt(*n.children[3]));
        return out;
    }

    IrNodePtr lower_for_init(const Node& n) {
        if (n.kind == NodeKind::VarDecl) return lower_var_decl(n);
        if (n.kind == NodeKind::ExprStmt) return lower_expr_stmt(n);
        return make_node(IrKind::Block, n);
    }

    IrNodePtr lower_return(const Node& n) {
        auto out = make_node(IrKind::Return, n);
        if (!n.children.empty() && n.children[0]) {
            auto expr = lower_expr(*n.children[0]);
            TypePtr ret_t = current_fn_ ? current_fn_->return_type : nullptr;
            if (ret_t && ret_t->kind == TypeKind::Reference) {
                // Return-by-reference: yield the bound storage as a
                // `Value*`, mirroring how reference parameters are
                // passed. The caller turns it back into a place when
                // the call result is used as an lvalue.
                out->children.push_back(bind_ref(std::move(expr), ret_t, n));
            } else {
                out->children.push_back(to_rvalue(std::move(expr)));
            }
        }
        return out;
    }

    IrNodePtr lower_expr_stmt(const Node& n) {
        auto out = make_node(IrKind::ExprStmt, n);
        if (!n.children.empty() && n.children[0]) {
            out->children.push_back(lower_expr(*n.children[0]));
        }
        return out;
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

        auto out = make_node(IrKind::VarDecl, n);
        out->var_ref = v_ptr;
        if (n.children.size() >= 3 && n.children[2]) {
            auto init = lower_expr(*n.children[2]);
            const bool is_ref = v_ptr->type
                && v_ptr->type->kind == TypeKind::Reference;
            out->children.push_back(is_ref
                ? bind_ref(std::move(init), v_ptr->type, n)
                : to_rvalue(std::move(init)));
        }
        return out;
    }

    IrNodePtr lower_expr(const Node& n) {
        switch (n.kind) {
            case NodeKind::IntegerLit: {
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = n.int_value;
                out->type = module_->types.int_t(32, true);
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
            case NodeKind::NameRef:
                return lower_name_ref(n);
            case NodeKind::BinaryOp:
                return lower_binary_op(n);
            case NodeKind::UnaryOp:
            case NodeKind::PostfixUnaryOp:
                return lower_unary_op(n);
            case NodeKind::CallExpr:
                return lower_call_expr(n);
            case NodeKind::MemberAccess:
                return lower_member_access(n);
            case NodeKind::ParenExpr:
                if (!n.children.empty() && n.children[0]) {
                    return lower_expr(*n.children[0]);
                }
                return placeholder(n, "empty paren-expr");
            default:
                return placeholder(n, "unsupported expression kind");
        }
    }

    IrNodePtr lower_name_ref(const Node& n) {
        if (!current_scope_) return placeholder(n, "no enclosing scope");
        LookupRequest req;
        req.path = {n.text};
        req.from_scope = current_scope_;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st_, req);

        // First-pass: a single ordinary-lookup hit that names a known
        // local / parameter or own class field.
        if (res.candidates.size() == 1) {
            const Declaration* d = res.candidates.front();
            if (d->kind == DeclKind::Variable) {
                if (auto it = var_map_.find(d); it != var_map_.end()) {
                    auto out = make_node(IrKind::VarRef, n);
                    out->var_ref = it->second;
                    out->type = it->second->type;
                    return out;
                }
                // Class member found via ordinary lookup (own only).
                if (current_class_ && this_var_
                    && d->ast_node
                    && d->owning_scope
                    && d->owning_scope->kind == ScopeKind::Class) {
                    std::size_t idx = 0;
                    bool ambiguous = false;
                    if (find_field(current_class_, n.text, idx, ambiguous)) {
                        return synthesize_this_field_access(n, idx);
                    }
                }
            }
        }

        // Fallback: ordinary lookup miss inside a method body — the
        // name may be an INHERITED member that the base-class scope
        // doesn't surface through find_direct. Walk the enclosing
        // class's flattened field list with diamond detection.
        if (current_class_ && this_var_) {
            std::size_t idx = 0;
            bool ambiguous = false;
            if (find_field(current_class_, n.text, idx, ambiguous)) {
                return synthesize_this_field_access(n, idx);
            }
            if (ambiguous) {
                emit_ambiguous_member(n, *current_class_, n.text);
                return placeholder(n, "ambiguous inherited field");
            }
        }
        return placeholder(n, "ambiguous or unresolved name");
    }

    // Build (FieldAccess (Deref (VarRef this)) idx).
    IrNodePtr synthesize_this_field_access(const Node& src, std::size_t idx) {
        auto this_ref = make_node(IrKind::VarRef, src);
        this_ref->var_ref = this_var_;
        this_ref->type = this_var_->type;

        auto deref = make_node(IrKind::UnaryOp, src);
        deref->un_op = UnOp::Deref;
        // Result of Deref is the pointee type — a struct lvalue.
        deref->type = module_->types.struct_of(current_class_);
        deref->children.push_back(std::move(this_ref));

        auto fa = make_node(IrKind::FieldAccess, src);
        fa->class_ref = current_class_;
        fa->field_index = static_cast<std::uint32_t>(idx);
        fa->type = current_class_->fields[idx].type;
        fa->children.push_back(std::move(deref));
        return fa;
    }

    IrNodePtr lower_binary_op(const Node& n) {
        if (n.children.size() < 2) return placeholder(n, "binary-op missing parts");
        if (n.punct_id == PunctuatorId::Assign) {
            auto out = make_node(IrKind::Assign, n);
            out->children.push_back(lower_expr(*n.children[0]));
            out->children.push_back(to_rvalue(lower_expr(*n.children[1])));
            if (out->children[0]) out->type = out->children[0]->type;
            return out;
        }
        BinOp op;
        if (!map_bin_op(n.punct_id, op)) {
            return placeholder(n, "binary-op operator not yet lowered");
        }
        auto out = make_node(IrKind::BinaryOp, n);
        out->bin_op = op;
        out->children.push_back(to_rvalue(lower_expr(*n.children[0])));
        out->children.push_back(to_rvalue(lower_expr(*n.children[1])));
        switch (op) {
            case BinOp::Lt: case BinOp::Le: case BinOp::Gt: case BinOp::Ge:
            case BinOp::Eq: case BinOp::Ne:
            case BinOp::LogicalAnd: case BinOp::LogicalOr:
                out->type = module_->types.bool_t();
                break;
            default:
                if (out->children[0]) out->type = out->children[0]->type;
                break;
        }
        return out;
    }

    IrNodePtr lower_unary_op(const Node& n) {
        if (n.children.empty()) return placeholder(n, "unary-op missing operand");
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
        if (!needs_lvalue) operand = to_rvalue(std::move(operand));
        if (operand) out->type = operand->type;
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
    bool find_field(Class* cls, std::string_view name,
                    std::size_t& out_index, bool& out_ambiguous) {
        out_ambiguous = false;
        bool found_own = false;
        std::size_t own_idx = 0;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (cls->field_origin[i] == cls && cls->fields[i].name == name) {
                if (found_own) { out_ambiguous = true; return false; }
                own_idx = i;
                found_own = true;
            }
        }
        if (found_own) { out_index = own_idx; return true; }

        std::size_t first_idx = 0;
        std::size_t match_count = 0;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (cls->fields[i].name == name) {
                if (match_count == 0) first_idx = i;
                ++match_count;
            }
        }
        if (match_count == 0) return false;
        if (match_count > 1) { out_ambiguous = true; return false; }
        out_index = first_idx;
        return true;
    }

    // Same shadowing / ambiguity rules but for methods. Two flat
    // method slots with the same name → ambiguous (covers both the
    // distinct-definitions case and the diamond case where the SAME
    // Function* appears twice via two inheritance paths).
    Function* find_method(Class* cls, std::string_view name,
                          bool& out_ambiguous) {
        out_ambiguous = false;
        Function* own_hit = nullptr;
        for (Function* m : cls->methods) {
            if (m->owning_class == cls && m->name == name) {
                if (own_hit) { out_ambiguous = true; return nullptr; }
                own_hit = m;
            }
        }
        if (own_hit) return own_hit;

        Function* first_hit = nullptr;
        std::size_t match_count = 0;
        for (Function* m : cls->methods) {
            if (m->name == name) {
                if (!first_hit) first_hit = m;
                ++match_count;
            }
        }
        if (!first_hit) return nullptr;
        if (match_count > 1) { out_ambiguous = true; return nullptr; }
        return first_hit;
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

        std::size_t idx = 0;
        bool ambiguous = false;
        if (find_field(cls, field_ast.text, idx, ambiguous)) {
            auto fa = make_node(IrKind::FieldAccess, n);
            fa->class_ref = cls;
            fa->field_index = static_cast<std::uint32_t>(idx);
            fa->type = cls->fields[idx].type;
            fa->children.push_back(std::move(obj_ir));
            return fa;
        }
        if (ambiguous) {
            emit_ambiguous_member(n, *cls, field_ast.text);
            return placeholder(n, "ambiguous member access");
        }
        // Could be a bare method-reference like `obj.foo` outside a
        // call. We don't model first-class function references in IR
        // yet; defer.
        return placeholder(n, "member is not a data field");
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
        if (callee.kind == NodeKind::NameRef) {
            Function* target = nullptr;
            if (callee.resolved_decl && callee.resolved_decl->ast_node) {
                auto it = fn_ast_to_ir_.find(callee.resolved_decl->ast_node);
                if (it != fn_ast_to_ir_.end()) target = it->second;
            }
            if (!target) return placeholder(n, "call target unresolved");
            auto out = make_node(IrKind::Call, n);
            out->callee = target;
            out->type = target->return_type;
            lower_call_args(n, *out, /*this_arg=*/nullptr);
            return out;
        }

        // Member call: callee is MemberAccess; punct_id is `.` or `->`.
        if (callee.kind == NodeKind::MemberAccess) {
            if (callee.children.size() < 2) {
                return placeholder(n, "member-call callee missing parts");
            }
            const Node& obj_ast = *callee.children[0];
            const Node& method_ast = *callee.children[1];
            if (method_ast.kind != NodeKind::NameRef) {
                return placeholder(n, "member-call method not NameRef");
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

            bool ambiguous = false;
            Function* method = find_method(cls, method_ast.text, ambiguous);
            if (ambiguous) {
                emit_ambiguous_member(n, *cls, method_ast.text);
                return placeholder(n, "ambiguous member call");
            }
            if (!method) return placeholder(n, "method not found");

            // Synthesise `this` argument as `AddrOf(obj)`. The object
            // must be an lvalue for AddrOf to make sense — in idiomatic
            // C++ `obj.m()` always has an lvalue receiver here.
            auto addr = make_node(IrKind::UnaryOp, callee);
            addr->un_op = UnOp::AddrOf;
            addr->type = module_->types.pointer_to(
                module_->types.struct_of(cls));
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
            auto lowered = lower_expr(*a);
            if (ref_type) {
                call_out.children.push_back(
                    bind_ref(std::move(lowered), ref_type, *a));
            } else {
                call_out.children.push_back(to_rvalue(std::move(lowered)));
            }
            ++i;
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

    IrNodePtr to_rvalue(IrNodePtr expr) {
        if (!expr) return expr;
        const bool is_lv = is_lvalue_kind(expr->kind)
                              || (expr->kind == IrKind::UnaryOp
                                   && expr->un_op == UnOp::Deref);
        if (!is_lv) return expr;
        auto wrap = std::make_unique<IrNode>();
        wrap->kind = IrKind::LValueToRValue;
        wrap->start_loc = expr->start_loc;
        wrap->ast_back = expr->ast_back;
        wrap->type = expr->type;
        wrap->children.push_back(std::move(expr));
        return wrap;
    }

    // Reference binding: produce the `Value*` the reference cell will
    // store. If the source is an lvalue, take its address. If the
    // source is already a reference-typed rvalue (e.g. a call
    // returning `T&`, or another reference variable being copied as a
    // reference), keep it — the payload is already `Value*`.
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
        // Already a reference-valued rvalue — leave it.
        return expr;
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

    struct BodyJob {
        Function* fn;
        const Node* fn_ast;
        Class* owning;
    };
    std::vector<BodyJob> pending_bodies_;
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
