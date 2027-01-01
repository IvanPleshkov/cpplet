#include "semantics/bind_capture_types.h"

#include "parser/ast.h"
#include "semantics/aggregate.h"
#include "semantics/ast_helpers.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/desugar_range_for.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/resolve_auto.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/scope_predicates.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using ast_helpers::is_auto_builtin;   // #1052 D1 — one definition

// Look up `name` in the scope chain rooted at `from`, returning the
// first hit that owns a usable type slot. Used to find the outer
// variable behind a capture so we can splice its type into the
// closure-class field.
const Declaration* find_outer_local(std::string_view name, Scope* start,
                                    std::uint32_t at);

// #1976 — `at` is the capture's document order: a block-scope variable
// declared AFTER it is not in scope there ([basic.scope.pdecl]/1), so
// the capture's type comes from the declaration `find_outer_local`
// reaches past it (`int q; { auto g = [=]{ return q; }; NC q; }`).
// `found`, when given, receives the variable whose type is returned.
const Node* outer_type_for_name(std::string_view name, Scope* from,
                                  SymbolTable& st, std::uint32_t at,
                                  const Declaration** found = nullptr) {
    LookupRequest req;
    req.path = {name};
    req.from_scope = from;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup_declared_before(st, req, at);   // #2612
    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Variable) continue;
        if (at && d->ast_node && d->ast_node->tu_order > at
            && d->owning_scope
            && scope_pred::is_function_local(d->owning_scope)) {
            const Declaration* e = find_outer_local(name, from, at);
            if (!e) break;
            d = e;
        }
        if (found) *found = d;
        if (const Node* const t = d->synthesized_type.get()) {
            // The `const` that a call operator gives its copy is not of the variable.
            return t->captured_const_added && t->children.size() == 1 && t->children[0]
                ? t->children[0].get() : t;
        }
        if (d->ast_node
            && (d->ast_node->kind == NodeKind::VarDecl
                 || d->ast_node->kind == NodeKind::ParamDecl
                 || d->ast_node->kind == NodeKind::FieldDecl)
            && !d->ast_node->children.empty()) {
            // `int v[] = {5, 3};` has the type `int[2]`, and so has its copy.
            complete_array_bound(st, *const_cast<Node*>(d->ast_node.get()), d->owning_scope);
            return d->ast_node->children[0].get();
        }
        if (found) *found = nullptr;
    }
    return nullptr;
}

// [dcl.fct]/5 — a captured PARAMETER declared `T a[N]` / `T a[]` is a
// `T*` (one declared with a function type a pointer to it): the closure
// member copies, or refers to, that pointer, never an array the caller
// did not pass. `outer_type_for_name` hands back the DECLARED type
// node — asked before the reference peel, so a reference to an array
// (`int (&a)[10]`, `using RA = int(&)[10]; RA a`) keeps its array — and
// the one adjustment, `adjust_array_parameter_type`, reads it through
// aliases (`using A10 = int[10]; A10 a`). When it adjusts, the adjusted
// type is built into `own` and returned in its place.
const Node* adjust_captured_param_type(const Declaration* d,
                                       const Node* t, NodePtr& own,
                                       SymbolTable& st,
                                       const Scope* scope) {
    if (!d || !t || !d->ast_node
        || d->ast_node->kind != NodeKind::ParamDecl) {
        return t;
    }
    own = deep_copy(*t);
    if (adjust_array_parameter_type(own, *d, st, scope, nullptr)) {
        return own.get();
    }
    own.reset();
    return t;
}

// Locate the synthesised closure class for a LambdaExpr by its
// stashed name. Searches Root's children AND every namespace body
// reachable from it: since #729 (363f4c51) `lower_lambdas` parks a
// closure at the FRONT of its INNERMOST ENCLOSING namespace body
// rather than at Root, so a Root-only scan silently misses every
// lambda written inside a `namespace { … }` — and each of the three
// callers below then returns early, so `[&]`/`[=]` expansion, capture
// field typing and init-capture syncing were all skipped for
// namespaced lambdas (#763: a `[&]` body's free names escaped the
// closure and resolved against namespace scope). Only the namespace
// spine is descended — closures are never parked anywhere else — so
// this stays proportional to the namespace structure, not the TU.
template <class F>
Node* for_each_parked_class(Node& root, const F& f) {
    for (auto& c : root.children) {
        if (!c) continue;
        if (c->kind == NodeKind::NamespaceDecl
            || c->kind == NodeKind::NamespaceBody) {
            if (Node* hit = for_each_parked_class(*c, f)) return hit;
            continue;
        }
        if (c->kind != NodeKind::ClassDecl) continue;
        if (c->children.empty() || !c->children[0]) continue;
        if (c->children[0]->kind != NodeKind::NameRef) continue;
        if (f(*c)) return c.get();
    }
    return nullptr;
}

// The same search by name, for one walk over the whole of `root`: a program
// of many units has one namespace with everything in it, and a scan of it
// per lambda is quadratic. No pass of this file adds or moves a class.
class ClosureClassIndex {
public:
    explicit ClosureClassIndex(Node& root) : root_(root), outer_(current_) {
        for_each_parked_class(root, [&](Node& c) {
            by_name_.emplace(c.children[0]->text, &c);   // the first wins
            return false;
        });
        current_ = this;
    }
    ClosureClassIndex(const ClosureClassIndex&) = delete;
    ClosureClassIndex& operator=(const ClosureClassIndex&) = delete;
    ~ClosureClassIndex() { current_ = outer_; }

    static Node* find(Node& root, std::string_view name) {
        if (current_ && &current_->root_ == &root) {
            auto it = current_->by_name_.find(name);
            return it == current_->by_name_.end() ? nullptr : it->second;
        }
        return for_each_parked_class(
            root, [&](Node& c) { return c.children[0]->text == name; });
    }

private:
    static thread_local ClosureClassIndex* current_;
    Node& root_;
    ClosureClassIndex* outer_;
    std::unordered_map<std::string_view, Node*> by_name_;
};
thread_local ClosureClassIndex* ClosureClassIndex::current_ = nullptr;

// Set while `bind_capture_types` runs: no base class that is a specialization
// is instantiated then, and its members are the ones its template declares.
thread_local SymbolTable* t_before_instantiation = nullptr;

// What an unqualified name at `from` is looked up with, a `definition` below: the symbol table when the
// dependent bases of the class are not examined ([temp.dep]/3). Those of `D<int>` are known in
// `template <> int D<int>::f() {...}`.
const SymbolTable* definition_at(const Scope* from, const SymbolTable& st) {
    for (const Scope* s = from; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
        if (s->ast_node && s->ast_node->is_concrete_member_specialization) return nullptr;
    return &st;
}

void inherited_members(const Declaration* cls, std::string_view name,
                       std::vector<Declaration*>& out, bool& ambiguous, const SymbolTable* definition) {
    collect_class_base_members(cls, name, out, ambiguous, nullptr, false, definition);
    if (!out.empty() || ambiguous || !t_before_instantiation) return;
    if (const Declaration* d = uninstantiated_base_member(*t_before_instantiation, cls, name, nullptr, definition != nullptr))
        out.push_back(const_cast<Declaration*>(d));
}

Node* find_closure_class(Node& root, std::string_view name) {
    return ClosureClassIndex::find(root, name);
}

// Replace the `auto` anchor inside a field's type slot with a deep
// copy of `outer_type`. Returns true on success. Mirrors the auto-
// anchor walker in resolve_auto.cpp but specialised for the two
// shapes we synth: bare `BuiltinType auto` (plain capture) or
// `ReferenceType(BuiltinType auto)` (by-ref capture).
bool splice_capture_type(Node& field_type, const Node& outer_type) {
    if (is_auto_builtin(field_type)) {
        return false;   // caller swaps in `outer_type` directly
    }
    if (field_type.kind == NodeKind::ReferenceType
        && !field_type.children.empty()
        && is_auto_builtin(*field_type.children[0])) {
        field_type.children[0] = deep_copy(outer_type);
        return true;
    }
    return false;
}

// True when `d` was declared inside a function body (a block-scope or
// function-scope name), i.e. a name that only exists while we are
// lexically inside that function.
bool decl_is_function_local(const Declaration& d) {
    for (const Scope* s = d.owning_scope; s; s = s->parent) {
        if (scope_pred::is_function_local(s)) return true;
        if (scope_pred::is_namespace_like(s)) return false;
    }
    return false;
}

// #917 — pin FUNCTION-LOCAL type names inside a capture-field type
// while we still stand in the scope the lambda was written in.
//
// The capture field's type is a verbatim copy of the captured
// variable's declared type, but the closure class it lands in has
// been HOISTED out of the function by `lower_lambdas` (to the front
// of the innermost enclosing NamespaceBody, Root when there is
// none). A function-local class named in that type — `unique_ptr<
// LocalStruct>&` for `[&]`-capturing a `unique_ptr<LocalStruct>` —
// is simply not visible from there, so every later pass that tries
// to resolve the copy fails.
//
// Failing to resolve it is not merely a local miss: the hoisted copy
// sits AHEAD of the function that declared the local class, so it is
// the FIRST `unique_ptr<LocalStruct>` request `instantiate_all`
// finds in tree order. It therefore seeds the registry entry with an
// unresolvable template argument, and the real use site inside the
// function — whose own argument DOES resolve — then just gets that
// broken instance back from the registry under the same canonical
// key. Symptom: `(Field ptr_ (Pointer ?))` and a Placeholder for
// every `p->member`.
//
// Namespace-scope names stay reachable from the closure's parked
// position (`lower_lambdas` keeps it in the same namespace body), so
// re-pinning those here would only duplicate — and risk pre-empting
// — the ordinary resolution passes. Two kinds of name are NOT
// reachable from there and so are pinned:
//
//   * function-local ones (#917, the original case), and
//   * CLASS-SCOPE ones (#1031): a lambda written inside a member
//     function may capture a variable whose declared type is a
//     NESTED type of the enclosing class, spelled unqualified
//     (`Ctx&` for `W::Ctx`). The parked closure sits at namespace
//     scope, where the unqualified nested name resolves to nothing,
//     so the capture field's type stays untyped — and with it every
//     `ctx.member` inside the body (`SubscriptExpr` then lowers to
//     Placeholder "subscript: base has no type").
//
// A class-scope name that ALSO exists at namespace scope is shadowed
// by the member inside the member function, so pinning the member is
// the correct reading there too. Dependent names are left to the
// ordinary passes: inside a template the spelling may only acquire
// its meaning after substitution.
bool decl_is_class_member(const Declaration& d) {
    return scope_pred::is_class(d.owning_scope);
}

// `shadowed` (#1296) names the spellings the CLOSURE itself declares —
// its `[]<class T>` template parameters. They mean the closure's own
// parameter, never whatever the enclosing block happens to call `T`,
// and pinning the block's meaning would be silent and catastrophic:
// `using T = ns::SC; auto f = []<class T>(T*) { return T::now(); };`
// answered `ns::SC::now()` instead of the deduced `Q::now()`, and an
// alias pin is the one `resolve_class_decl` trusts ahead of its own
// scope walk (lower_type.cpp, CB-205). Null = nothing to shadow.
void pin_local_type_names(Node& n, Scope* from, SymbolTable& st,
                          const std::unordered_set<std::string_view>*
                              shadowed = nullptr) {
    if (n.kind == NodeKind::NameRef && !n.resolved_decl && !n.text.empty()
        && !n.is_dependent
        && !(shadowed && shadowed->count(n.text))) {
        LookupRequest req;
        req.path = {n.text};
        req.from_scope = from;
        req.kind = LookupKind::TypeOnly;
        req.tu = n.tu_index;
        LookupResult res = lookup(st, req);
        for (const Declaration* d : res.candidates) {
            if (d->kind != DeclKind::Type) continue;
            if (!decl_is_function_local(*d) && !decl_is_class_member(*d)) break;
            n.resolved_decl = d;
            break;
        }
    }
    // A QualifiedName's components are resolved relative to the
    // qualifier, not to `from` — leave the whole subtree to the
    // ordinary passes. A function-local name can never be the tail
    // of a qualified-id anyway.
    if (n.kind == NodeKind::QualifiedName) return;
    for (auto& c : n.children) {
        if (c) pin_local_type_names(*c, from, st, shadowed);
    }
}

// The capture field named `name` in a closure ClassBody, or nullptr.
Node* find_capture_field(Node& classbody, std::string_view name) {
    if (name.empty()) return nullptr;
    for (auto& c : classbody.children) {
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (c->children.size() < 2 || !c->children[1]) continue;
        const Node& nm = *c->children[1];
        if (nm.kind == NodeKind::NameRef && nm.text == name) return c.get();
    }
    return nullptr;
}

// Every capture-field name the closure class already declares. Those
// names belong to the closure — an outer local copied/referenced into
// it, or an init-capture's own entity — and they SHADOW a same-named
// member of the enclosing class ([expr.prim.lambda.capture]: the
// capture is what the name denotes inside the body). Both body
// rewrites below must therefore leave them alone; without this a
// `[=]` lambda that captured a local `v` while also capturing `this`
// rewrote the body's `v` into `this->__this->v` and silently read the
// MEMBER instead of the captured local (#857).
void collect_capture_field_names(
        const Node& classbody,
        std::unordered_set<std::string_view>& out) {
    for (const auto& c : classbody.children) {
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (c->children.size() < 2 || !c->children[1]) continue;
        const Node& nm = *c->children[1];
        if (nm.kind == NodeKind::NameRef) out.insert(nm.text);
    }
}

// Find the closure's `operator()` FuncDef inside the ClassBody. The
// operator may be wrapped by a `TemplateDecl` (C++20 explicit-tparams
// or `auto`-parameter lambdas) and/or, inside it, a `DeclModifierList`
// (`static` call-operator from C++23 P1169) —
// TemplateDecl(DeclModifierList(static, FuncDef)), the order
// `build_closure_class` and the abbreviation pass both produce.
// Returns null when the shape is unexpected.
Node* find_operator_def(Node& classbody) {
    for (auto& c : classbody.children) {
        if (!c) continue;
        Node* candidate = c.get();
        if (candidate->kind == NodeKind::TemplateDecl
            && !candidate->children.empty()) {
            candidate = candidate->children.back().get();
        }
        if (candidate && candidate->kind == NodeKind::DeclModifierList
            && !candidate->children.empty()) {
            candidate = candidate->children.back().get();
        }
        // #2630 — a coroutine lambda's closure also holds the resume
        // function `synth_coroutine_frames` spliced ahead of the
        // operator (lower_coroutines.cpp), named by a plain NameRef.
        if (candidate && candidate->kind == NodeKind::FuncDef
            && !(candidate->children.size() > 1 && candidate->children[1]
                 && candidate->children[1]->kind == NodeKind::NameRef)) {
            return candidate;
        }
    }
    return nullptr;
}

// #1296 — the names a GENERIC closure declares itself: the
// `[]<class T>` TemplateParamList `build_closure_class` wraps the synth
// `operator()` in. They shadow every enclosing spelling inside the
// closure's own signature, so `pin_local_type_names` must leave them
// alone. Mirrors `lower_lambdas.cpp`'s `declared_name` for the three
// template-parameter kinds: the name is children[0] for a type
// parameter, children[1] for a non-type / template-template one, and
// `Node::text` when the parser left it there (ast.h:249).
void collect_closure_tparam_names(const Node& classbody,
                                  std::unordered_set<std::string_view>& out) {
    for (auto& c : classbody.children) {
        if (!c) continue;
        // A `static` call operator's DeclModifierList sits INSIDE the
        // TemplateDecl (`find_operator_def`).
        Node* candidate = c.get();
        if (candidate->kind != NodeKind::TemplateDecl) continue;
        if (candidate->children.empty() || !candidate->children[0]) continue;
        const Node& tpl = *candidate->children[0];
        if (tpl.kind != NodeKind::TemplateParamList) continue;
        for (const auto& p : tpl.children) {
            if (!p) continue;
            std::string_view nm;
            if (p->kind == NodeKind::TemplateTypeParam) {
                if (!p->children.empty() && p->children[0]
                    && p->children[0]->kind == NodeKind::NameRef) {
                    nm = p->children[0]->text;
                }
            } else if (p->kind == NodeKind::TemplateNonTypeParam
                       || p->kind == NodeKind::TemplateTemplateParam) {
                if (p->children.size() >= 2 && p->children[1]
                    && p->children[1]->kind == NodeKind::NameRef) {
                    nm = p->children[1]->text;
                }
            } else {
                continue;
            }
            if (nm.empty()) nm = p->text;
            if (!nm.empty()) out.insert(nm);
        }
    }
}

// Every Declaration `name` has as a member (data member or member
// function) of the class scope `cls`. Direct members first; on a MISS
// the transitive bases are searched too, because an inherited member
// is just as much a member of `cls` for [expr.prim.lambda.capture]
// purposes (#829 — a `find_direct`-only probe left `[this]`/`[=]`/
// `[&]` bodies referring to a base member unrewritten, so the name
// escaped the closure and lowered to a Placeholder).
//
// The fallback is STRICT: a direct bucket that exists but holds no
// value-kind declaration (a nested type, say) still stops the walk —
// a derived declaration hides the base one, which is the same
// own-members-hide-inherited rule `collect_class_base_members`
// documents and the qualified-lookup path in lookup.cpp obeys.
//
// All THREE users of this probe must keep agreeing on the verdict —
// the implicit-capture trigger, the `[this]` body rewrite, and the
// static-member qualifier — because a name one accepted but another
// left alone would produce a `__this` field nothing ever reads (or a
// rewrite with no field to read through). Ambiguity across two base
// paths is not our business — routing the reference through `__this`
// preserves the shape a later phase diagnoses.
void collect_member_decls(const Scope* cls, std::string_view name,
                            std::vector<const Declaration*>& out, const SymbolTable* definition) {
    if (!cls) return;
    if (const auto* hit = cls->find_direct(name)) {
        for (const Declaration* d : *hit) {
            // #1889 — a constructor is never found by name lookup
            // ([class.ctor.general]/1): the class's own name inside a
            // member body is the injected-class-name ([class.pre]/2), a
            // TYPE, never a member access. The ctors are filed under
            // the class's name all the same, so a bare `M` in a member
            // lambda (`M sub{k};`, `M(*this, …)`) read as a member
            // function and was rewritten into `this->__this->M`. The
            // same rule lookup.cpp's walk_chain applies (#1727) and
            // the base walk below already obeys (#1192).
            if (d->ast_node && semantics::is_ctor_node(*d->ast_node)) continue;
            // A destructor is filed there, too, and is named `~M` only.
            if (d->ast_node && (d->ast_node->kind == NodeKind::DtorDef
                                || d->ast_node->kind == NodeKind::DtorDecl)) continue;
            if (d->kind == DeclKind::Variable
                || d->kind == DeclKind::Function) {
                out.push_back(d);
            }
        }
        // A direct bucket stops the walk even when it holds no
        // value-kind declaration — see the STRICT note above.
        return;
    }
    if (!cls->owning_decl || cls->owning_decl->bases.empty()) return;
    std::vector<Declaration*> inherited;
    bool ambiguous = false;
    inherited_members(cls->owning_decl, name, inherited, ambiguous, definition);
    for (const Declaration* d : inherited) {
        if (d && (d->kind == DeclKind::Variable
                   || d->kind == DeclKind::Function)) {
            out.push_back(d);
        }
    }
}

const Declaration* class_member_decl(const Scope* cls,
                                       std::string_view name,
                                       SymbolTable& st, const SymbolTable* definition) {
    std::vector<const Declaration*> cands;
    collect_member_decls(cls, name, cands, definition);
    if (!cands.empty()) return cands.front();
    if (!cls || !cls->owning_decl || cls->find_direct(name)) return nullptr;
    // A member of the object in a base that has no instance yet.
    const Declaration* const d = uninstantiated_base_member(st, cls->owning_decl, name, nullptr, definition != nullptr);
    return d && (d->kind == DeclKind::Variable || d->kind == DeclKind::Function) && !d->is_static_member
        && !(d->ast_node && semantics::is_ctor_node(*d->ast_node)) ? d : nullptr;
}

// #3222 — a member no scope holds yet: `using T::S;` in the template `cls`.
// What it names is a value, an object member or a static one, so the closure
// reaches it through `__this`.
bool using_brings_member(const Scope* cls, std::string_view name) {
    return cls && cls->owning_decl && !cls->find_direct(name)
        && using_declaration_of_value(*cls->owning_decl, name) != nullptr;
}

// #3381 — `struct A : pick<true>::type`: what the base is, the instantiation tells. A
// name in the body of a lambda that means nothing from `from` is a member of it, where
// it is written as a value. (`T x;` can be one of its types.) A call `f(x)` can find
// `f` by its arguments, if a namespace has one.
void collect_members_of_unnamed_base(const Node& n, const Scope* cls, Scope* from, SymbolTable& st,
                                     std::unordered_set<const Node*>& out) {
    if (!cls || !cls->owning_decl || scope_inside_template(cls)
        || !is_or_derives_from(*cls->owning_decl, st.classes_with_unnamed_base)) return;
    const auto names = [&](std::string_view name) {
        LookupRequest req;
        req.path = {name};
        req.from_scope = from;
        return lookup(st, req).candidates;
    };
    // `d` or `m(1)` with a `d` or an `m` of a namespace or of a class around `cls`, which the one of the base hides.
    const auto is_around = [cls](const Scope* in) {
        const Scope* s = cls->parent;
        while (s && s != in) s = s->parent;
        return s || scope_pred::is_namespace_like(in);
    };
    // A base that depended on a parameter hides nothing, but in `template <> int D<int>::f() {...}`.
    bool of_one_class = false;
    for (const Scope* s = from; s && s != cls; s = s->parent)
        of_one_class = of_one_class || (s->ast_node && s->ast_node->is_concrete_member_specialization);
    const auto is_hidden = [&](std::string_view name, const auto& found) {
        return std::all_of(found.begin(), found.end(), [&](const Declaration* d) { return d && d->owning_scope && is_around(d->owning_scope); })
            && is_object_member_of_base_by_type(st, *cls->owning_decl, name, of_one_class);
    };
    const auto in_namespace = [&](std::string_view name) {
        return std::any_of(st.all_decls().begin(), st.all_decls().end(), [&](const auto& d) {
            return d && d->name == name && d->kind == DeclKind::Function
                && (!d->owning_scope || !scope_pred::is_class(d->owning_scope)); });
    };
    const std::function<void(const Node&, bool)> visit = [&](const Node& at, bool in_value) {
        std::size_t values = 0;     // the children from here on are values
        switch (at.kind) {
        case NodeKind::BinaryOp: case NodeKind::UnaryOp: case NodeKind::ReturnStmt: case NodeKind::ArgList:
        case NodeKind::ExprStmt: case NodeKind::SubscriptExpr: case NodeKind::TernaryExpr: case NodeKind::CallExpr:
        case NodeKind::IfStmt: case NodeKind::WhileStmt: case NodeKind::CommaExpr: case NodeKind::PostfixUnaryOp:
        case NodeKind::InitList: case NodeKind::ForStmt: case NodeKind::DoStmt: case NodeKind::SwitchStmt: break;
        case NodeKind::CastExpr: case NodeKind::NamedCast: case NodeKind::Capture: values = 1; break;
        case NodeKind::VarDecl: case NodeKind::RangeForStmt: values = 2; break;
        case NodeKind::ParenExpr: values = in_value ? 0 : 1; break;
        default: values = at.children.size();
        }
        for (std::size_t i = 0; i < at.children.size(); ++i) {
            const Node* const c = at.children[i].get();
            if (!c) continue;
            const bool with_arguments = at.kind == NodeKind::CallExpr && i == 0 && at.children.size() > 1
                && at.children[1] && !at.children[1]->children.empty();
            if ((i >= values || (at.kind == NodeKind::MemberAccess && i == 0)) && c->kind == NodeKind::NameRef
                && !c->is_global_qualified && c->text.substr(0, 2) != "__") {
                const auto found = names(c->text);
                if ((found.empty() && !(with_arguments && in_namespace(c->text))) || is_hidden(c->text, found)) out.insert(c);
            }
            visit(*c, i >= values && !(at.kind == NodeKind::CallExpr && i == 0));   // `(T)(x)`
        }
    };
    visit(n, false);
}

// Is the member function of `cls` around `from` a static one?
bool in_static_member_function(const Scope* from, const Scope* cls) {
    const Node* fn = nullptr;
    for (const Scope* s = from; s && s != cls; s = s->parent)
        if (s->kind == ScopeKind::Function && s->ast_node
            && s->ast_node->kind != NodeKind::LambdaExpr) fn = s->ast_node;
    if (!fn || !cls) return false;
    for (const auto& [name, decls] : cls->by_name)
        for (const Declaration* d : decls)
            if (d->ast_node == fn) return d->is_static_member;
    // `template <> int C<int>::f() {...}`: the class holds the declaration in `C`.
    const Node* const name = fn->kind == NodeKind::FuncDef && fn->children.size() > 1 ? fn->children[1].get() : nullptr;
    const auto* const own = name && name->kind == NodeKind::QualifiedName && !name->children.empty()
            && name->children.back() ? cls->find_direct(name->children.back()->text) : nullptr;
    return own && std::any_of(own->begin(), own->end(), [](const Declaration* d) { return d->is_static_member; });
}

// `[&] { return n; }` in `template <> int C<int>::f() {...}`: may the instance have a member `n`
// where the template `C` has none?
bool instance_may_bring_member(Scope* from, std::string_view name, SymbolTable& st) {
    LookupRequest req;
    req.path = {name};
    req.from_scope = from;
    const LookupResult res = lookup(st, req);
    const Declaration* const d = res.candidates.empty() ? nullptr : res.candidates.front();
    return (!d || (d->owning_scope && scope_pred::is_namespace_like(d->owning_scope)))
        && member_of_instance_may_hide(from, d);
}

// Does `cls` declare `name` as an ENUMERATOR — `struct S { enum { N =
// 4 }; };` or a scoped/named enum's constant? An enumerator is
// inherently object-free (it isn't even a Variable, so
// `collect_member_decls` never reports it and `is_static_member` is
// not set on it), yet it escapes the hoisted closure body exactly like
// a `static const` does: the bare `N` finds nothing at namespace scope
// and the array bound it feeds folds to a zero extent. Same direct-
// then-bases shape as `collect_member_decls`, same STRICT stop on a
// direct bucket.
bool class_member_is_enumerator(const Scope* cls, std::string_view name, const SymbolTable* definition) {
    if (!cls) return false;
    if (const auto* hit = cls->find_direct(name)) {
        for (const Declaration* d : *hit) {
            if (d->kind == DeclKind::Enumerator) return true;
        }
        return false;
    }
    if (!cls->owning_decl || cls->owning_decl->bases.empty()) return false;
    std::vector<Declaration*> inherited;
    bool ambiguous = false;
    inherited_members(cls->owning_decl, name, inherited, ambiguous, definition);
    for (const Declaration* d : inherited) {
        if (d && d->kind == DeclKind::Enumerator) return true;
    }
    return false;
}

// Does `cls` declare `name` as a member TYPE — a nested class, enum,
// or type alias?  Fourth user of the shared probe, and object-free for
// the same reason an enumerator is: the hoisted closure body's bare
// `Nested` finds nothing at namespace scope, so the variable it
// declares comes out untyped and every use of it lowers to a
// `Placeholder`. `collect_member_decls` reports only Variable and
// Function declarations, so neither of the other users sees a type
// name — which is what makes qualifying it here safe: they meet a
// QualifiedName afterwards and skip it. Same direct-then-bases shape
// and same STRICT stop on a direct bucket as the two probes above.
// #943.
bool class_member_is_type(const Scope* cls, std::string_view name, const SymbolTable* definition) {
    if (!cls) return false;
    if (const auto* hit = cls->find_direct(name)) {
        for (const Declaration* d : *hit) {
            if (d->kind == DeclKind::Type) return true;
        }
        return false;
    }
    if (!cls->owning_decl || cls->owning_decl->bases.empty()) return false;
    std::vector<Declaration*> inherited;
    bool ambiguous = false;
    inherited_members(cls->owning_decl, name, inherited, ambiguous, definition);
    for (const Declaration* d : inherited) {
        if (d && d->kind == DeclKind::Type) return true;
    }
    return false;
}

// True when `name` names member(s) of `cls` and EVERY declaration
// behind it needs no object: a STATIC member, or an ENUMERATOR. Third
// user of the shared probe (#857): such a member must be qualified
// (`Cls::name`) rather than routed through `__this` — see
// `StaticMemberQualifier`. The all-or-nothing rule keeps a mixed
// static/non-static overload set on the OLD `__this` path, so the
// three users can never disagree about a single name: either it is
// wholly object-free (qualified here, then invisible to the two below
// because they skip QualifiedName), or it is not (untouched here). An
// enumerator is reported by NEITHER of the other two users, which is
// consistent for the same reason: they see a QualifiedName by then.
bool class_member_is_all_static(const Scope* cls, std::string_view name, const SymbolTable* definition) {
    std::vector<const Declaration*> cands;
    collect_member_decls(cls, name, cands, definition);
    if (cands.empty()) return class_member_is_enumerator(cls, name, definition);
    for (const Declaration* d : cands) {
        if (!d->is_static_member) return false;
    }
    return true;
}

// The qualified name `B::m` or `B::m<int>` of an expression, or null.
const Node* qualified_name_of(const Node& n) {
    const Node* q = n.kind == NodeKind::TemplateId && !n.children.empty() ? n.children[0].get() : &n;
    if (!q || q->kind != NodeKind::QualifiedName || q->children.size() < 2 || !q->children.back()
        || is_global_qualified_name(*q)) return nullptr;
    return q;
}

// What the qualified name `q` names in a member function of `cls`: a non-static
// member of `cls` or of a base, which is one of `*this`
// ([class.mfct.non.static]/3). `Unknown`: the base is a parameter of the
// template `cls`. `first_named`: what a one-name qualifier (`B`) denotes.
enum class ObjectMember { No, Yes, Unknown };
ObjectMember names_object_member(const Scope* cls, const Node& q, SymbolTable& st,
                                 const Declaration** first_named = nullptr) {
    const Declaration* const derived = cls ? cls->owning_decl : nullptr;
    if (!derived) return ObjectMember::No;
    const Node& member = *q.children.back();
    if (member.kind != NodeKind::NameRef || member.text.empty()) return ObjectMember::No;
    // `B`, `ns::B`, `B<int>`.
    if (!q.children[0]) return ObjectMember::No;
    NodePtr qualifier = deep_copy(q.children.size() > 2 ? q : *q.children[0]);
    if (q.children.size() > 2) qualifier->children.pop_back();
    LookupRequest req;
    if (qualifier->kind == NodeKind::QualifiedName) {
        for (const auto& c : qualifier->children) {
            if (!c || (c->kind != NodeKind::NameRef && c.get() != qualifier->children.back().get()))
                return ObjectMember::No;
            req.path.push_back(c->kind == NodeKind::TemplateId && !c->children.empty()
                                   ? c->children[0]->text : c->text);
        }
    } else {
        req.path = {qualifier->kind == NodeKind::TemplateId && !qualifier->children.empty()
                        ? qualifier->children[0]->text : qualifier->text};
    }
    req.from_scope = const_cast<Scope*>(cls);
    req.kind = LookupKind::TypeOnly;
    req.tu = q.tu_index;
    const Declaration* named = nullptr;
    for (const Declaration* d : lookup(st, req).candidates) {
        if (d && scope_pred::is_template_params(d->owning_scope) && !d->introduced_scope)
            return has_base_written(derived, d->name) ? ObjectMember::Unknown : ObjectMember::No;
        if (d && d->kind == DeclKind::Type) { named = d; break; }
    }
    if (!named) return ObjectMember::No;
    if (first_named && qualifier->kind == NodeKind::NameRef) *first_named = named;
    // An alias names its class. A template can have no instance yet.
    for (int hop = 0; named && !named->introduced_scope && hop < 16; ++hop) {
        const Declaration* const alias = named;
        qualifier->resolved_decl = alias;
        named = class_decl_for_type(*qualifier, st, cls, st.instance_registry());
        const Node* target = named || !alias->ast_node ? nullptr : ast_helpers::alias_target_of(*alias->ast_node);
        if (target && target->kind == NodeKind::TemplateId && !target->children.empty()) target = target->children[0].get();
        if (!target || target->kind != NodeKind::NameRef) continue;
        req.path = {target->text};
        req.from_scope = alias->owning_scope;
        for (const Declaration* d : lookup(st, req).candidates)
            if (d && d->kind == DeclKind::Type && d != alias) { named = d; break; }
    }
    const Scope* in = named == derived ? cls : own_or_base_scope(derived, named);
    std::vector<const Declaration*> found;
    collect_member_decls(in, member.text, found, nullptr);
    for (const Declaration* d : found)
        if (!d->is_static_member) return ObjectMember::Yes;
    return ObjectMember::No;
}

// #1703 — the INITIALIZERS of a nested lambda's init-captures
// (`[self = *this]`, `[v = m]`): unlike the nested body, they are
// evaluated in the frame the nested lambda is written in
// ([expr.prim.lambda.capture]/6) — inside a closure's `operator()`,
// where the nested closure is built from them. Every walk that treats
// a nested LambdaExpr as a boundary still owes them its own frame's
// rule. Calls `f` on each initializer slot.
template<class Le, class F>
void for_each_nested_capture_init(Le& le, F&& f) {
    if (le.children.empty() || !le.children[0]
        || le.children[0]->kind != NodeKind::CaptureList) return;
    for (auto& cap : le.children[0]->children) {
        if (!cap || cap->keyword_id == KeywordId::This) continue;
        if (cap->children.size() < 2) continue;
        for (std::size_t i = 1; i < cap->children.size(); ++i) {
            if (cap->children[i]) f(cap->children[i]);
        }
    }
}

// Rewrite the closure's `operator()` body to route outer-member
// references through the captured `this` pointer. After this pass:
//
//   member             → this->__this->member       (NameRef rewrite)
//   this               → this->__this                (ThisExpr rewrite)
//   this->member       → this->__this->member        (MemberAccess inner)
//
// Where `this` is the closure's implicit receiver and `__this` is the
// synth field holding the outer class' `this` pointer. Nested
// LambdaExpr aren't descended — they carry their own capture rules —
// except for their init-capture initializers (#1703, above).
struct BodyRewriter {
    const Scope* outer_class_scope;
    std::string_view this_field_name;  // usually "__this"
    // `[*this]` capture: the field stores the object BY VALUE, so
    // member accesses use `.` (the outer-this expression `this->
    // __this` is already an lvalue object). For `[this]` the field
    // is a pointer and we keep using `->`.
    bool star_this = false;
    // Names the call operator declares itself (parameters and body
    // locals). They shadow a same-named outer member, so rewriting
    // them would be wrong twice over: the reference means the local,
    // and the DECLARATION's own name child would be rewritten into a
    // MemberAccess (`int this->__this->v = 3;`).
    const std::unordered_set<std::string_view>* shadowed = nullptr;
    // #870 — the per-instance route (no `StaticMemberQualifier` ran):
    // an object-free member (all-static / enumerator) needs no object
    // and is reached through the closure's `lambda_enclosing` edge, so
    // it is not routed through `__this`.
    bool leave_object_free = false;
    // #870 — when set, each `__this` NameRef the rewrite builds is
    // pinned to this field (the per-instance closure's own field).
    const Declaration* this_field_decl = nullptr;
    // #870 r3 — the references in the body a declaration of the body
    // ITSELF hides (`collect_body_shadowed_refs`): position- and
    // block-aware, so it is a set of NameRef NODES, not of names.
    const std::unordered_set<const Node*>* shadowed_refs = nullptr;
    // `collect_members_of_unnamed_base`.
    const std::unordered_set<const Node*>* of_unnamed_base = nullptr;
    SymbolTable* st = nullptr;
    const SymbolTable* definition = nullptr;

    // `B::m`, `B::m<int>` for a member of the outer object. `B` is looked up from
    // the class; the closure is elsewhere.
    bool pin_qualified_outer_member(Node& n) const {
        const Node* const q = qualified_name_of(n);
        if (!q || !st) return false;
        Node* first = q->children[0].get();
        Node* head = first && first->kind == NodeKind::TemplateId && !first->children.empty()
            ? first->children[0].get() : first;
        if (!head || (shadowed_refs && shadowed_refs->count(head))
            || (shadowed && shadowed->count(head->text))) return false;
        const Declaration* named = nullptr;
        if (names_object_member(outer_class_scope, *q, *st, &named) != ObjectMember::Yes) return false;
        if (named && !first->resolved_decl) first->resolved_decl = named;
        return true;
    }

    // `outer.name` or `outer->name`.
    NodePtr member_of_outer(NodePtr name) {
        auto ma = std::make_unique<Node>();
        ma->kind = NodeKind::MemberAccess;
        ma->punct_id = star_this ? PunctuatorId::Dot : PunctuatorId::Arrow;
        ma->start_loc = name->start_loc;
        ma->end_loc = name->end_loc;
        ma->children.push_back(make_outer_obj(*name));
        ma->children.push_back(std::move(name));
        return ma;
    }

    bool is_outer_member(const Node& ref) const {
        if (shadowed_refs && shadowed_refs->count(&ref)) return false;
        std::string_view name = ref.text;
        if (shadowed && shadowed->count(name)) return false;
        if (leave_object_free
            && class_member_is_all_static(outer_class_scope, name, definition)) {
            return false;
        }
        return class_member_decl(outer_class_scope, name, *st, definition)
            || using_brings_member(outer_class_scope, name)
            || (of_unnamed_base && of_unnamed_base->count(&ref));
    }

    // Build the expression for "the outer object". For `[this]`
    // capture this is `this->__this` (pointer field); for `[*this]`
    // it's still `this->__this` — the difference shows up at the
    // SECOND level (member access uses `.` vs `->`).
    NodePtr make_outer_obj(const Node& loc_src) {
        auto this_expr = std::make_unique<Node>();
        this_expr->kind = NodeKind::ThisExpr;
        // #2300 T7d-4 — the CLOSURE's own object (`int_value` 2), not the
        // enclosing one a user-written `this` in a lambda denotes: its cv
        // is the call operator's (`closure_object_is_const`), so a member
        // of a `[*this]` copy is const in a non-mutable lambda.
        this_expr->int_value = 2;
        this_expr->start_loc = loc_src.start_loc;
        this_expr->end_loc = loc_src.end_loc;
        auto field = std::make_unique<Node>();
        field->kind = NodeKind::NameRef;
        field->text = this_field_name;
        field->resolved_decl = this_field_decl;
        field->start_loc = loc_src.start_loc;
        field->end_loc = loc_src.end_loc;
        auto ma = std::make_unique<Node>();
        ma->kind = NodeKind::MemberAccess;
        ma->punct_id = PunctuatorId::Arrow;
        ma->start_loc = loc_src.start_loc;
        ma->end_loc = loc_src.end_loc;
        ma->children.push_back(std::move(this_expr));
        ma->children.push_back(std::move(field));
        return ma;
    }

    void rewrite(NodePtr& node) {
        if (!node) return;
        // Don't descend into nested LambdaExpr — that lambda has its
        // own capture machinery and any rewrites here would
        // double-substitute its body when the inner closure's body
        // gets visited. Its init-capture initializers are this frame's.
        if (node->kind == NodeKind::LambdaExpr) {
            for_each_nested_capture_init(*node,
                                         [&](NodePtr& e) { rewrite(e); });
            return;
        }
        // Class declarations inside the body (rare) — leave alone.
        if (node->kind == NodeKind::ClassDecl) return;

        // `this` → outer-this. For `[this]` capture the result is a
        // pointer (the field is `EnclosingClass*`); for `[*this]`
        // the user wrote `this`, which by the standard then refers
        // to a pointer to the captured object copy — semantically
        // `&(this->__this)`. We synthesize that explicitly for
        // `[*this]` and just the bare outer access for `[this]`.
        // #2300 T7d-4 review r1 B3 / r2 — the lambda's `this` stays a
        // `ThisExpr` — a PRVALUE ([expr.prim.this]/2) to every semantic
        // predicate — whose one child is the closure's capture
        // `this->__this` it reads (`[this]`: the captured pointer's
        // VALUE, never the member a `S*&&` would bind) or, for `[*this]`
        // (`int_value` 1), whose ADDRESS it is. Lowering emits that read
        // / address itself (lower_expr's ThisExpr arm), so no operator
        // lookup ever sees it: a synthesized `+this->__this` /
        // `&this->__this` was captured by a user `operator+` / `operator&`
        // template ([over.match.oper]/1 allows none for a pointer).
        // Already rewritten (a child): left alone.
        if (node->kind == NodeKind::ThisExpr) {
            if (!node->children.empty() || node->int_value == 2) return;   // 2: the closure's own
            auto t = std::make_unique<Node>();
            t->kind = NodeKind::ThisExpr;
            t->start_loc = node->start_loc;
            t->end_loc = node->end_loc;
            t->int_value = star_this ? 1 : 0;
            t->children.push_back(make_outer_obj(*node));
            node = std::move(t);
            return;
        }
        // NameRef matching an outer-class member → `outer-obj.name`
        // or `outer-obj->name` depending on capture kind.
        // #1242 — `::name` inside the lambda body names the GLOBAL
        // namespace; the enclosing class's member of the same name is
        // not a candidate, so the receiver rewrite must not claim it.
        if (node->kind == NodeKind::NameRef
            && !node->is_global_qualified
            && is_outer_member(*node)) {
            auto name_copy = std::make_unique<Node>();
            name_copy->kind = NodeKind::NameRef;
            name_copy->text = node->text;
            name_copy->start_loc = node->start_loc;
            name_copy->end_loc = node->end_loc;
            auto outer_this = make_outer_obj(*node);
            auto ma = std::make_unique<Node>();
            ma->kind = NodeKind::MemberAccess;
            // `[this]` stores a pointer — use `->`.
            // `[*this]` stores the object — use `.`.
            ma->punct_id = star_this ? PunctuatorId::Dot
                                      : PunctuatorId::Arrow;
            ma->start_loc = node->start_loc;
            ma->end_loc = node->end_loc;
            ma->children.push_back(std::move(outer_this));
            ma->children.push_back(std::move(name_copy));
            node = std::move(ma);
            return;
        }
        // #1704 — `tf<int>` naming an outer member TEMPLATE: the
        // receiver goes in front of the WHOLE template-id
        // (`this->__this->tf<int>`), the shape `this->tf<int>` parses
        // to. Reaching the head NameRef through the generic descent
        // below built `TemplateId(this->__this->tf, <int>)`, a callee
        // no member-call path resolves ("call target unresolved").
        // The template arguments are rewritten as before.
        if (node->kind == NodeKind::TemplateId && !node->children.empty()
            && node->children[0]
            && node->children[0]->kind == NodeKind::NameRef
            && !node->children[0]->is_global_qualified
            && is_outer_member(*node->children[0])) {
            for (std::size_t i = 1; i < node->children.size(); ++i) {
                rewrite(node->children[i]);
            }
            node = member_of_outer(std::move(node));
            return;
        }
        // An operand that is a type-id as far as the parser knows.
        if ((node->kind == NodeKind::SizeofType || node->kind == NodeKind::DecltypeExpr)
            && node->children.size() == 1 && node->children[0]
            && qualified_name_of(*node->children[0])) return;
        // `&B::m` is a pointer to member ([expr.unary.op]/4).
        if (node->kind == NodeKind::UnaryOp && node->punct_id == PunctuatorId::Amp
            && node->children.size() == 1 && node->children[0]
            && qualified_name_of(*node->children[0])) return;
        // `B::m()` for a member of the enclosing class or of a base is
        // `this->B::m()`. No other qualified name goes through the capture.
        if (pin_qualified_outer_member(*node)) {
            for (std::size_t i = 1; node->kind == NodeKind::TemplateId && i < node->children.size(); ++i)
                rewrite(node->children[i]);
            node = member_of_outer(std::move(node));
            return;
        }
        if (node->kind == NodeKind::QualifiedName) return;
        // DesignatedInit: `children[0]` is the DESIGNATOR — a member
        // name of the type being initialised, not a reference to
        // anything in scope. `P p = { .x = 1 };` inside a `[this]`
        // lambda of a class that also has an `x` rewrote the
        // designator into `this->__this->x` and the initialiser
        // stopped being an initialiser at all.
        if (node->kind == NodeKind::DesignatedInit) {
            if (node->children.size() >= 2) rewrite(node->children[1]);
            return;
        }
        // MemberAccess: only rewrite the receiver (children[0]).
        // The NameRef at children[1] is the *field name* — a member-
        // name is never a stand-alone reference and must stay a bare
        // NameRef so member lookup can read it. `this->v` becomes
        // `(this->__this)->v` via receiver-only rewrite.
        if (node->kind == NodeKind::MemberAccess) {
            if (!node->children.empty()) {
                // `this->m` reaches the outer object directly:
                // `this->__this->m` (`[this]`) or `this->__this.m`
                // (`[*this]`), no prvalue wrapper on the receiver.
                Node* r = node->children[0].get();
                if (r && r->kind == NodeKind::ThisExpr && r->children.empty()
                    && node->punct_id == PunctuatorId::Arrow) {
                    node->children[0] = make_outer_obj(*r);
                    if (star_this) node->punct_id = PunctuatorId::Dot;
                } else {
                    rewrite(node->children[0]);
                }
            }
            return;
        }
        for (auto& c : node->children) rewrite(c);
    }
};

// `(m) + 1` is a sum and `m < a > (b)` two comparisons when `m` is a member of
// the outer class that is no template. The rewriters below leave no name there
// for `resolve_ambiguous` to look up, so the reading is chosen before them.
struct MemberAmbiguity {
    const Scope* outer_class_scope;
    SymbolTable& st;
    const std::unordered_set<std::string_view>& shadowed;
    const std::unordered_set<const Node*>& shadowed_refs;
    const SymbolTable* definition;
    bool changed = false;

    bool names_value_member(const Node& name, bool in_cast) const {
        const Node* first = &name;
        while (first->kind != NodeKind::NameRef) {
            if (first->children.empty() || !first->children[0]) return false;
            first = first->children[0].get();
        }
        if (shadowed_refs.count(first) || shadowed.count(first->text)) return false;
        if (&name != first) {
            const Node* const q = qualified_name_of(name);
            return in_cast && q && names_object_member(outer_class_scope, *q, st) == ObjectMember::Yes;
        }
        if (first->is_global_qualified) return false;
        const Declaration* const member = class_member_decl(outer_class_scope, first->text, st, definition);
        return member && (in_cast || !member->is_template);
    }

    void settle(NodePtr& node) {
        if (!node || node->kind == NodeKind::LambdaExpr || node->kind == NodeKind::ClassDecl) return;
        if (node->kind == NodeKind::Ambiguous && node->children.size() == 2 && node->children[1]) {
            // `Ambiguous(CastExpr(NAME, …) …, BinaryOp)` or
            // `Ambiguous(CallExpr(TemplateId(NAME, …), …), BinaryOp)`.
            const Node* alt = node->children[0].get();
            while (alt && alt->kind == NodeKind::BinaryOp && !alt->children.empty())
                alt = alt->children[0].get();
            const bool cast = alt && alt->kind == NodeKind::CastExpr;
            const Node* name = alt && (cast || alt->kind == NodeKind::CallExpr) && !alt->children.empty()
                ? alt->children[0].get() : nullptr;
            if (name && !cast)
                name = name->kind == NodeKind::TemplateId && !name->children.empty()
                    ? name->children[0].get() : nullptr;
            if (name && names_value_member(*name, cast)) {
                NodePtr chosen = std::move(node->children[1]);
                node = std::move(chosen);
                changed = true;
            }
        }
        for (auto& c : node->children) settle(c);
    }
};

// The class-name path a hoisted closure has to spell to reach a
// STATIC member of the class the lambda was written in: `Inner` for a
// plain class, `Outer::Inner` for a nested one. `lower_lambdas` parks
// the closure at the front of the innermost enclosing NAMESPACE body,
// so the namespace levels are spelled the same from where it landed
// and only the CLASS levels it escaped need naming. Returns false for
// any shape whose name isn't a plain NameRef (an anonymous class, a
// specialization header) — the caller then leaves the body alone
// rather than synthesizing a path it can't justify.
bool build_class_path(const Scope* cls,
                        std::vector<std::string_view>& out) {
    std::vector<std::string_view> rev;
    const Scope* s = cls;
    for (; s && s->kind == ScopeKind::Class; s = s->parent) {
        if (!s->ast_node || s->ast_node->kind != NodeKind::ClassDecl
            || s->ast_node->children.empty()
            || !s->ast_node->children[0]) {
            return false;
        }
        const Node& nm = *s->ast_node->children[0];
        if (nm.kind != NodeKind::NameRef || nm.text.empty()) return false;
        rev.push_back(nm.text);
    }
    if (rev.empty()) return false;
    // A class local to a function of a template is another one in each instance.
    if (s && (s->kind == ScopeKind::Block || s->kind == ScopeKind::Function))
        for (; s; s = s->parent)
            if (scope_pred::is_template_params(s)) return false;
    out.assign(rev.rbegin(), rev.rend());
    return true;
}

// Rewrite bare references to STATIC members of the enclosing class
// into explicit `Cls::name` paths inside the closure's `operator()`
// body (#857).
//
// A static member needs no object, so — unlike the non-static case
// `BodyRewriter` handles — nothing about it drags in a this-capture,
// and nothing else pinned the name either: the closure class is
// hoisted OUT of the class the lambda was written in, so the copied
// body's `twice` / `N` resolved against namespace scope, found
// nothing, and lowered to a Placeholder. Naming the class is what a
// user would have to write from the closure's new home, and it is
// what makes the reference work in EVERY context:
//
//   * with no capture at all (`[]`, `[&x]`) — where there is no
//     `__this` field to route through in the first place;
//   * in a constant-expression position (`int a[N]`) — a
//     `this->__this->N` member access is not one, a `Cls::N` path is.
//
// Runs BEFORE `BodyRewriter` and leaves a QualifiedName behind, which
// that rewriter skips, so the two never touch the same reference.
// Idempotent for the same reason.
struct StaticMemberQualifier {
    const Scope* outer_class_scope;
    const std::vector<std::string_view>* class_path;
    // Same shadow set `BodyRewriter` uses: call-operator parameters,
    // body locals, and the closure's own capture fields all denote
    // something other than the member.
    const std::unordered_set<std::string_view>* shadowed = nullptr;
    // Same per-reference set `BodyRewriter` uses (#870 r3).
    const std::unordered_set<const Node*>* shadowed_refs = nullptr;
    // In a static member function: what `using T::h;` brings needs no object.
    SymbolTable* st = nullptr;
    const SymbolTable* definition = nullptr;
    bool in_static_member = false;

    bool is_hidden(const Node& ref) const {
        return (shadowed_refs && shadowed_refs->count(&ref))
            || (shadowed && shadowed->count(ref.text));
    }

    bool is_outer_static(const Node& ref) const {
        if (is_hidden(ref)) return false;
        std::string_view name = ref.text;
        if (class_member_is_all_static(outer_class_scope, name, definition)) return true;
        // #943 — a nested TYPE of the enclosing class needs exactly the
        // same qualification. `MacroDefinition def;` inside a lambda in
        // `Preprocessor::init_predefined_macros` is the shape that
        // stopped the execution ladder's phase 4.
        return class_member_is_type(outer_class_scope, name, definition);
    }

    NodePtr make_qualified(const Node& src) const {
        auto qn = std::make_unique<Node>();
        qn->kind = NodeKind::QualifiedName;
        qn->start_loc = src.start_loc;
        qn->end_loc = src.end_loc;
        for (std::string_view comp : *class_path) {
            auto part = std::make_unique<Node>();
            part->kind = NodeKind::NameRef;
            part->text = comp;
            part->start_loc = src.start_loc;
            part->end_loc = src.end_loc;
            qn->children.push_back(std::move(part));
        }
        auto leaf = std::make_unique<Node>();
        leaf->kind = NodeKind::NameRef;
        leaf->text = src.text;
        leaf->start_loc = src.start_loc;
        leaf->end_loc = src.end_loc;
        qn->children.push_back(std::move(leaf));
        return qn;
    }

    // `Colour::Green` → `Host::Colour::Green`: a new QualifiedName
    // with the class path in front of the existing components.
    NodePtr reroot_at_class(NodePtr node) const {
        auto qn = std::make_unique<Node>();
        qn->kind = NodeKind::QualifiedName;
        qn->start_loc = node->start_loc;
        qn->end_loc = node->end_loc;
        for (std::string_view comp : *class_path) {
            auto part = std::make_unique<Node>();
            part->kind = NodeKind::NameRef;
            part->text = comp;
            part->start_loc = node->start_loc;
            part->end_loc = node->end_loc;
            qn->children.push_back(std::move(part));
        }
        for (auto& c : node->children) qn->children.push_back(std::move(c));
        return qn;
    }

    void rewrite(NodePtr& node) const {
        if (!node) return;
        // Same boundaries as `BodyRewriter`: a nested lambda carries
        // its own capture rules and is rewritten from its own copy, a
        // class declared in the body is not ours, and an explicit
        // qualified path is already spelled out. A nested lambda's
        // init-capture initializers are this frame's (#1703).
        if (node->kind == NodeKind::LambdaExpr) {
            for_each_nested_capture_init(*node,
                                         [&](NodePtr& e) { rewrite(e); });
            return;
        }
        if (node->kind == NodeKind::ClassDecl) return;
        if (node->kind == NodeKind::QualifiedName) {
            // #943 — "already spelled out" holds only for a path whose
            // ROOT is visible from namespace scope. A path rooted at a
            // member TYPE of the enclosing class (`Colour::Green` for
            // a nested `enum class Colour`) is exactly as unreachable
            // from the hoisted closure as the bare name would be.
            // Re-root it; every other qualified path is untouched, one
            // written `::ns::Q` first of all (#1308).
            if (!is_global_qualified_name(*node)
                && !node->children.empty() && node->children[0]
                && node->children[0]->kind == NodeKind::NameRef
                && !is_hidden(*node->children[0])
                && class_member_is_type(outer_class_scope,
                                        node->children[0]->text, definition)
                // `B::m` of the object: `BodyRewriter` writes `this->B::m`.
                && !(st && names_object_member(outer_class_scope, *node, *st) == ObjectMember::Yes)) {
                node = reroot_at_class(std::move(node));
            }
            return;
        }
        if (node->kind == NodeKind::MemberAccess) {
            // Receiver only — `children[1]` is the member-name slot,
            // which must stay a bare NameRef for member lookup.
            if (!node->children.empty()) rewrite(node->children[0]);
            return;
        }
        if (node->kind == NodeKind::DesignatedInit) {
            // Value only — `children[0]` is the designator, a member
            // name of the initialised type (see `BodyRewriter`).
            if (node->children.size() >= 2) rewrite(node->children[1]);
            return;
        }
        // #1242 — as in `BodyRewriter`: a `::name` was sent to the
        // global namespace, so re-rooting it at the enclosing class
        // would name a different entity.
        if (node->kind == NodeKind::NameRef
            && !node->is_global_qualified
            && is_outer_static(*node)) {
            node = make_qualified(*node);
            return;
        }
        if (in_static_member && node->kind == NodeKind::NameRef && !node->is_global_qualified
            && !is_hidden(*node) && using_brings_member(outer_class_scope, node->text)) {
            // `T::h`, as the using-declaration spells it: the class has no such
            // member of its own.
            const Node* used = using_declaration_of_value(*outer_class_scope->owning_decl,
                                                          node->text);
            if (used && used->kind == NodeKind::QualifiedName) {
                NodePtr named = deep_copy(*used);
                named->start_loc = node->start_loc;
                named->end_loc = node->end_loc;
                node = std::move(named);
            }
            return;
        }
        for (auto& c : node->children) rewrite(c);
    }
};

// Names bound by a lambda's own parameter list — they shadow any
// same-named enclosing local, so they are never captured.
void collect_param_names(const Node& le,
                           std::unordered_set<std::string_view>& out) {
    for (const auto& ch : le.children) {
        if (!ch || ch->kind != NodeKind::ParamList) continue;
        for (const auto& p : ch->children) {
            if (!p || p->kind != NodeKind::ParamDecl) continue;
            if (p->children.size() < 2 || !p->children[1]) continue;
            if (p->children[1]->kind == NodeKind::NameRef) {
                out.insert(p->children[1]->text);
            }
        }
    }
}

}  // namespace

// `int&` for `R` with `using R = int&;`, or null.
static const Node* reference_named_by_alias(const Node& type, const Scope* from, SymbolTable& st) {
    const Node* const name = ast_helpers::peel_cv(&type);
    if (!name || (name->kind != NodeKind::NameRef && name->kind != NodeKind::QualifiedName
                  && name->kind != NodeKind::TemplateId)) return nullptr;
    const Node* const meant = peel_type_alias_chain(name, st, from, st.instance_registry());
    return meant && meant->kind == NodeKind::ReferenceType && !tree_has_dependent_name_ref(*meant) ? meant : nullptr;
}

// See bind_capture_types.h.
NodePtr declared_by_decltype(const Node& type, const Declaration* entity, SymbolTable& st, bool calls) {
    if (const Node* const meant = calls && entity && entity->owning_scope
            ? reference_named_by_alias(type, entity->owning_scope, st) : nullptr) return deep_copy(*meant);
    if (type.kind != NodeKind::DecltypeExpr || type.children.size() != 1 || !type.children[0]
        || ast_helpers::is_decltype_auto(type) || !entity || !entity->owning_scope) return nullptr;
    const std::function<bool(const Node&)> only_names = [&](const Node& n) {
        switch (n.kind) {
            case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::ParenExpr:
            case NodeKind::SubscriptExpr: case NodeKind::MemberAccess: case NodeKind::UnaryOp:
            case NodeKind::IntegerLit:
                return std::all_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return !c || only_names(*c); });
            default:
                return false;
        }
    };
    if (!calls && !only_names(*type.children[0])) return nullptr;
    NodePtr named = infer_decltype_type(type, st, entity->owning_scope);
    const std::function<bool(const Node&)> open = [&](const Node& n) {
        return n.kind == NodeKind::DecltypeExpr || is_auto_builtin(n)
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && open(*c); });
    };
    return !named || open(*named) || tree_has_dependent_name_ref(*named) ? nullptr : std::move(named);
}

// See bind_capture_types.h.
void note_captured_as(Node& field, const Node& declared, const Declaration* entity) {
    using As = Node::CapturedAs;
    const As outer = entity && entity->ast_node ? entity->ast_node->captured_as : As::None;
    // The `&` of `auto& [c, n] = m;` is the hidden variable's, not `c`'s.
    const Node* own = &declared;
    if (own->kind == NodeKind::ReferenceType && entity && structured_binding_declares_reference(*entity)
        && !own->children.empty() && own->children[0]) own = own->children[0].get();
    field.captured_const_added = outer != As::None && entity->ast_node->captured_const_added;
    field.captured_as = outer != As::None && outer != As::Own ? outer
        : own->kind != NodeKind::ReferenceType ? As::Object
        : own->punct_id == PunctuatorId::LogicalAnd ? As::RvalueRef : As::LvalueRef;
}

// True for a hoisted closure class (`__lambda_N`) — an enclosing
// lambda's frame rather than a user class. Exported (bind_capture_types.h)
// for `mark_superseded_pattern_closures` (instantiate_closures.cpp, c6f5).
bool is_closure_class_decl(const Node& cls) {
    if (cls.kind != NodeKind::ClassDecl || cls.children.empty()
        || !cls.children[0]) {
        return false;
    }
    const Node& nm = *cls.children[0];
    return nm.kind == NodeKind::NameRef
        && nm.text.rfind("__lambda_", 0) == 0;
}

namespace {

bool is_closure_class_scope(const Scope* s) {
    return scope_pred::is_class(s) && s->ast_node
        && is_closure_class_decl(*s->ast_node);
}

// The class whose `this` a lambda written at `from` would capture:
// the nearest enclosing Class scope, but only when that class is a
// USER class. A hoisted closure class is NOT one: inside a closure's
// `operator()` the user-visible `this` is the enclosing frame's
// captured `__this`, never the closure object, so a member of the
// closure (a capture field of the ENCLOSING lambda) must never be
// mistaken for a member of "the" class ([expr.prim.lambda.capture]/7
// speaks of the innermost enclosing non-static member function, and
// a synthesized `operator()` is not one of the user's).
//
// This is what makes `[this]` handling single-shot: `lower_lambdas`
// leaves one LambdaExpr copy per closure in user code and one inside
// the enclosing closure's `operator()`, and both are walked by both
// passes here — only the user-code copy has a user class above it.
const Scope* enclosing_user_class(const Scope* from) {
    const Scope* s = from;
    while (s && s->kind != ScopeKind::Class) s = s->parent;
    return is_closure_class_scope(s) ? nullptr : s;
}

// Names declared inside `n` itself (locals and parameters). From
// their declaration on they shadow a same-named member, so they must
// neither drag in an implicit this-capture nor be touched by the body
// rewrite. `descend_lambdas` matches the caller's own boundary: the
// this-capture trigger pulls names out of nested lambdas
// (`collect_free_body_names` does), the body rewrite stops at them.
void collect_decl_names(const Node& n,
                          std::unordered_set<std::string_view>& out,
                          bool descend_lambdas) {
    if (!descend_lambdas && n.kind == NodeKind::LambdaExpr) return;
    if ((n.kind == NodeKind::VarDecl || n.kind == NodeKind::ParamDecl)
        && n.children.size() >= 2 && n.children[1]
        && n.children[1]->kind == NodeKind::NameRef) {
        out.insert(n.children[1]->text);
    }
    for (const auto& c : n.children) {
        if (c) collect_decl_names(*c, out, descend_lambdas);
    }
}

// #870 r3 — the references in a closure's `operator()` body that a
// declaration of the body ITSELF hides from the enclosing class
// ([basic.lookup.unqual]). Every name a block scope of the body
// introduces hides a same-named member, WHATEVER its kind — a
// variable, an enumerator of an unscoped enum, a local class or enum,
// a `using` alias or typedef, a structured binding, a
// using-declaration — but only from its point of declaration
// on ([basic.scope.pdecl]) and only inside the block (or the
// `for` / `if` / `while` / `switch` statement) that declares it. So
// the answer is per REFERENCE, not per name: the walk visits the body
// in source order with one frame per node, each declaration adds the
// names it declares to its parent's frame at its point of
// declaration, and a NameRef met while its spelling is in some frame
// is recorded. The walk works on the AST alone because the
// per-instance closure's body (instantiate_closures.cpp `synthesize_for_lambda`)
// is a fresh copy no Scope tree covers — both routes need the same
// answer from the same code. Nested lambdas are not entered (their
// own rewrite handles them, as in both rewriters); a local class is
// entered only for its name.
namespace {
// A name the body leaves to the enclosing frame. `Operand`: it stands in an
// unevaluated operand whose type does not depend on whether the name is the
// entity or a const copy of it (`decltype(x.m)`), and captures nothing
// ([expr.prim.lambda.capture]/7); `Name`: it is that operand (`sizeof(x)`).
// `OperandIfPointer`, `OperandIfBuiltin`:
// that holds for a pointer (`decltype(*p)`), for a pointer or an array
// (`sizeof(a[0])`); a class has its own operator, which may ask for const.
struct FreeName {
    enum Use { Read, Name, Operand, OperandIfPointer, OperandIfBuiltin };
    std::string_view name;
    Use use = Read;
};

// The name the operand of the `sizeof` or `decltype` `n` starts with.
const Node* name_of_operand(const Node& n, FreeName::Use& use) {
    const bool size = n.kind == NodeKind::SizeofExpr;
    if ((!size && n.kind != NodeKind::DecltypeExpr) || n.children.size() != 1) return nullptr;
    const Node* e = n.children[0].get();
    if (size) e = ast_helpers::peel_parens(e);   // `decltype((x))` is another type
    use = e && e->kind == NodeKind::NameRef ? FreeName::Name : FreeName::Operand;
    const auto indirect = size ? FreeName::OperandIfBuiltin : FreeName::OperandIfPointer;
    while (e && e->kind == NodeKind::MemberAccess && e->children.size() == 2 && e->children[1]
           && e->children[1]->kind == NodeKind::NameRef) {
        if (use != FreeName::Operand) return nullptr;
        if (e->punct_id != PunctuatorId::Dot) use = indirect;
        e = e->children[0].get();
    }
    if (e && ((e->kind == NodeKind::UnaryOp && e->punct_id == PunctuatorId::Star)
              || (e->kind == NodeKind::SubscriptExpr && e->children.size() == 2 && e->children[1]
                  && e->children[1]->kind == NodeKind::IntegerLit))) {
        if (use != FreeName::Operand || e->children.empty()) return nullptr;
        use = indirect;
        e = e->children[0].get();
    }
    return e && e->kind == NodeKind::NameRef ? e : nullptr;
}

struct BodyShadowWalk {
    std::vector<std::unordered_set<std::string_view>> frames;
    std::unordered_set<const Node*>& out;
    // #1976 — the capture-candidate mode (`collect_free_body_names`):
    // when set, every NameRef that NO declaration of the body hides at
    // its position is appended here — the references that can name an
    // entity of the enclosing frame ([expr.prim.lambda.capture]/7), in
    // source order. The walk then also follows the capture-candidate
    // boundaries the old by-name scan had: a QualifiedName and a
    // MemberAccess field name are not free names, and a nested lambda
    // is entered through its capture list and (for a nested default
    // capture) its body, with its own parameters and init-captures
    // declared in a fresh frame.
    std::vector<FreeName>* free_out = nullptr;

    bool visible(std::string_view name) const {
        for (const auto& f : frames) {
            if (f.count(name)) return true;
        }
        return false;
    }

    static void declare(std::unordered_set<std::string_view>& frame,
                        const Node* name) {
        if (name && name->kind == NodeKind::NameRef && !name->text.empty()) {
            frame.insert(name->text);
        }
    }

    // `c` is a child of the node whose frame is `frames[fi]`.
    void visit_child(const Node& c, std::size_t fi) {
        switch (c.kind) {
        case NodeKind::DeclModifierList:
            // `constexpr int n = 30;` / `static …`: the specifiers wrap
            // the declaration, which still declares into THIS frame.
            for (const auto& k : c.children) {
                if (k) visit_child(*k, fi);
            }
            return;
        case NodeKind::VarDecl:
        case NodeKind::ParamDecl:
            // The point of declaration follows the declarator and
            // precedes the initializer: `int n = n;` reads the local.
            if (c.children.size() >= 2 && c.children[1]
                && c.children[1]->kind == NodeKind::NameRef) {
                if (c.children[0]) visit(*c.children[0]);
                declare(frames[fi], c.children[1].get());
                for (std::size_t i = 1; i < c.children.size(); ++i) {
                    if (c.children[i]) visit(*c.children[i]);
                }
                return;
            }
            break;
        case NodeKind::TypedefDecl:
        case NodeKind::UsingAliasDecl: {
            // The alias is declared after its type-id.
            const Node* name = ast_helpers::alias_name_of(c);
            for (const auto& k : c.children) {
                if (k && k.get() != name) visit(*k);
            }
            declare(frames[fi], name);
            if (name) visit(*name);
            return;
        }
        case NodeKind::StructuredBindingDecl:
            // `auto [a, b] = init;` — the bindings (the BracketGroup's
            // NameRefs) are not visible in their own initializer.
            if (c.children.size() >= 2 && c.children[1]
                && c.children[1]->kind == NodeKind::BracketGroup) {
                for (std::size_t i = 0; i < c.children.size(); ++i) {
                    if (i != 1 && c.children[i]) visit(*c.children[i]);
                }
                for (const auto& b : c.children[1]->children) {
                    declare(frames[fi], b.get());
                }
                visit(*c.children[1]);
                return;
            }
            break;
        case NodeKind::UsingDecl:
            // `using ns::v;` declares `v` in this block.
            if (!c.children.empty() && c.children[0]
                && c.children[0]->kind == NodeKind::QualifiedName
                && !c.children[0]->children.empty()) {
                visit(*c.children[0]);
                declare(frames[fi], c.children[0]->children.back().get());
                return;
            }
            break;
        case NodeKind::ClassDecl:
            // Declared at its class-head; its body is not ours.
            if (!c.children.empty()) declare(frames[fi], c.children[0].get());
            return;
        case NodeKind::EnumDecl: {
            const ast_helpers::EnumDeclParts parts =
                ast_helpers::enum_decl_parts(c);
            declare(frames[fi], parts.name);
            if (parts.base) visit(*parts.base);
            // A scoped enum's enumerators live in the enum's own scope
            // (scope_builder.cpp's EnumDecl case: `keyword_id == Class`).
            const bool scoped = c.keyword_id == KeywordId::Class;
            for (std::size_t i = parts.first_enumerator;
                 i < c.children.size(); ++i) {
                const Node* e = c.children[i].get();
                if (!e) continue;
                // An enumerator is declared after its definition.
                for (std::size_t j = 1; j < e->children.size(); ++j) {
                    if (e->children[j]) visit(*e->children[j]);
                }
                if (!scoped && !e->children.empty()) {
                    declare(frames[fi], e->children[0].get());
                }
            }
            return;
        }
        default:
            break;
        }
        visit(c);
    }

    void visit_nested_lambda(const Node& n) {
        if (n.children.empty() || !n.children[0]) return;
        const Node& inner_caps = *n.children[0];
        if (inner_caps.kind != NodeKind::CaptureList) return;
        std::unordered_set<std::string_view> own;
        for (const auto& c : inner_caps.children) {
            if (!c || c->keyword_id == KeywordId::This) continue;
            if (c->children.empty() || !c->children[0]) continue;
            if (c->children.size() >= 2) {
                // An init-capture: its initialiser is evaluated in THIS
                // frame; its name is the nested lambda's own.
                for (std::size_t i = 1; i < c->children.size(); ++i) {
                    if (c->children[i]) visit(*c->children[i]);
                }
                if (c->children[0]->kind == NodeKind::NameRef) {
                    own.insert(c->children[0]->text);
                }
                continue;
            }
            // An explicit `[y]` / `[&y]` names an entity of this frame.
            if (c->children[0]->kind == NodeKind::NameRef) {
                visit(*c->children[0]);
            }
        }
        const bool inner_default =
            inner_caps.punct_id == PunctuatorId::Assign
            || inner_caps.punct_id == PunctuatorId::Amp;
        if (!inner_default || n.children.size() < 2 || !n.children.back()) {
            return;
        }
        collect_param_names(n, own);
        frames.emplace_back(std::move(own));
        visit(*n.children.back());
        frames.pop_back();
    }

    void visit(const Node& n) {
        if (n.kind == NodeKind::LambdaExpr) {
            if (free_out) {
                visit_nested_lambda(n);
            } else {
                // #1703 — the rewrites now reach a nested lambda's
                // init-capture initializers, so a body local hiding a
                // member must be seen there too.
                for_each_nested_capture_init(
                    n, [&](const NodePtr& e) { visit(*e); });
            }
            return;
        }
        if (free_out) {
            if (n.kind == NodeKind::QualifiedName
                || n.kind == NodeKind::CaptureList) {
                return;
            }
            if (n.kind == NodeKind::MemberAccess) {
                // Only the receiver; the field-name child is not a name
                // of the enclosing frame.
                if (!n.children.empty() && n.children[0]) {
                    visit(*n.children[0]);
                }
                return;
            }
            if (n.kind == NodeKind::NameRef && !visible(n.text)) {
                free_out->push_back({n.text});
            }
            FreeName::Use use;
            if (const Node* name = name_of_operand(n, use); name && !visible(name->text)) {
                free_out->push_back({name->text, use});
                return;
            }
        }
        if (n.kind == NodeKind::NameRef && visible(n.text)) out.insert(&n);
        frames.emplace_back();
        const std::size_t fi = frames.size() - 1;
        for (const auto& c : n.children) {
            if (c) visit_child(*c, fi);
        }
        frames.pop_back();
    }
};
}  // namespace

void collect_body_shadowed_refs(const Node& body,
                                std::unordered_set<const Node*>& out) {
    BodyShadowWalk w{{}, out};
    w.visit(body);
}

// #1976 — the names a default capture may have to capture: the body's
// NameRefs that no declaration of the body itself hides at their
// position ([basic.lookup.unqual], [basic.scope.pdecl]) — decided per
// REFERENCE, so `for (int q …) … q …` inside the body never names an
// enclosing `q`, while `int r = q; int q = 2;` still reads the outer one
// in its first reference.
namespace {
void collect_free_body_names(const Node& body,
                             std::vector<FreeName>& out) {
    std::unordered_set<const Node*> shadowed;
    BodyShadowWalk w{{}, shadowed};
    w.free_out = &out;
    w.visit(body);
}

// Does the use `use` of the local `d` capture nothing. A pack is captured
// element by element, whatever its use. A structured binding and what an
// enclosing lambda has captured are known by their name alone
// (`infer_decltype_type`): `sizeof(x)`, not `sizeof(x.m)`.
bool names_only_an_operand(SymbolTable& st, const Declaration& d, FreeName::Use use,
                           std::uint32_t at) {
    if (use == FreeName::Read) return false;
    const Declaration* entity = entity_behind_capture(st, d, at);
    const Node* node = entity ? entity->ast_node.get() : nullptr;
    if (!node || node->is_pack) return false;
    // A closure in a template can be one class for all instances. The name of
    // what it cannot tell apart there is found through the capture alone.
    if (across_instances(st, *entity) == AcrossInstances::Unknown) return false;
    // Nor is a constant (`B<k>` in the same body) without the value or the type.
    if (constant_of_template(*entity)) {
        if (node->children.empty() || !node->children[0] || type_contains_auto_anchor(*node->children[0])) return false;
        const Node* init = node->children.size() > 2 ? node->children[2].get() : nullptr;
        if (!init || !(semantics::is_template_arg_literal(*init) || semantics::fold_template_arg(*init, st))) return false;
    }
    if (use == FreeName::Name) return true;
    if (entity != &d || node->kind == NodeKind::StructuredBindingDecl) return false;
    if (use == FreeName::Operand) return true;
    if (node->children.empty() || !node->children[0]) return false;
    const NodeKind type = node->children[0]->kind;
    return type == NodeKind::PointerType
        || (type == NodeKind::ArrayType && use == FreeName::OperandIfBuiltin);
}
}  // namespace

// True when the body needs the enclosing object's `this` for a reason
// the bare-name scan cannot see: an explicit `this` / `this->m`, or a
// nested lambda that captures `this` itself. Both read through EVERY
// enclosing lambda frame, so nested LambdaExprs are descended (unlike
// in `collect_free_body_names`, where only names of THIS frame matter).
bool body_uses_this(const Node& n) {
    if (n.kind == NodeKind::ThisExpr && n.int_value != 2) return true;
    if (n.kind == NodeKind::Capture && n.keyword_id == KeywordId::This) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && body_uses_this(*c)) return true;
    }
    return false;
}

// Does the body, or that of a lambda in it, read a member of the object by a
// qualified name: `B::m`, `B::f()`? An unevaluated operand does not.
bool body_names_object_member(const Node& n, const Scope* cls, SymbolTable& st) {
    switch (n.kind) {
    case NodeKind::ClassDecl:
    case NodeKind::SizeofExpr:
    case NodeKind::SizeofType:
    case NodeKind::DecltypeExpr:
    case NodeKind::NoexceptExpr:
        return false;
    case NodeKind::MemberAccess:
        return !n.children.empty() && n.children[0] && body_names_object_member(*n.children[0], cls, st);
    case NodeKind::UnaryOp:
        if (n.punct_id == PunctuatorId::Amp && n.children.size() == 1 && n.children[0]
            && qualified_name_of(*n.children[0])) return false;
        break;
    default:
        break;
    }
    if (const Node* q = qualified_name_of(n))
        return names_object_member(cls, *q, st) != ObjectMember::No;
    for (const auto& c : n.children)
        if (c && body_names_object_member(*c, cls, st)) return true;
    return false;
}

// Find a Variable Declaration for `name` that lives in a Function
// or Block scope walked up from `start`, stopping when we exit the
// enclosing function. Returns null when the name resolves to a
// class member, a global, or a name in the closure's own scope.
//
// #1976 — `at` is the lambda expression's document order (#682
// `stamp_tu_order`): a block-scope variable whose declaration FOLLOWS
// the lambda is not in scope there ([basic.scope.pdecl]/1), so it is
// skipped and the walk goes on outward. Zero on either side (a node
// synthesized after the stamp, e.g. an enclosing closure's capture
// field) means "no position" and the declaration is kept.
// The Function scope `fn` of an ENCLOSING function, met on the walk
// outward from a lambda: may the walk go on past it? Two enclosing
// functions are not a frame boundary for a nested lambda's capture,
// because what lies beyond them is what that function itself captures
// ([expr.prim.lambda.capture]/7-8 — a name a nested lambda odr-uses
// is odr-used by the enclosing lambda's compound statement too, so a
// `[=]` / `[&]` there captures it in turn):
//   - a closure's `operator()`, whose class scope holds the enclosing
//     lambda's own capture fields (the copy of a nested LambdaExpr
//     `lower_lambdas` left inside that `operator()`) — including the
//     member-TEMPLATE `operator()` of a generic lambda, whose Function
//     scope hangs off the template-parameter scope, not the class
//     (#1525: `[&](auto x) { auto e = [&](int f) { return a + f; }; }`
//     left `a` uncaptured in `e`);
//   - a LambdaExpr in user code with a capture-default (#1707). The
//     user-code copy of a nested lambda is the copy a TEMPLATE
//     instance builds its per-instance closures from
//     (instantiate_closures.cpp `synthesize_for_lambda`), and the enclosing
//     lambda declares only its parameters and its EXPLICIT captures in
//     its own scope (scope_builder `register_lambda_expr` — found
//     above, before this check); a name its `[=]` / `[&]` captures
//     implicitly lives further out, at the enclosing function's local.
//     Stopping here left the instance's nested closure without the
//     field: `ambiguous or unresolved name: base`.
// A lambda with no capture-default captures nothing implicitly, so the
// name is not reachable from inside it: the walk stops.
bool enclosing_frame_reaches_outward(const Scope& fn) {
    const Scope* p = fn.parent;
    if (scope_pred::is_template_params(p)) p = p->parent;
    if (is_closure_class_scope(p)) return true;
    const Node* le = fn.ast_node;
    if (!le || le->kind != NodeKind::LambdaExpr || le->children.empty()
        || !le->children[0]
        || le->children[0]->kind != NodeKind::CaptureList) {
        return false;
    }
    const PunctuatorId dflt = le->children[0]->punct_id;
    return dflt == PunctuatorId::Assign || dflt == PunctuatorId::Amp;
}

const Declaration* find_outer_local(std::string_view name,
                                      Scope* start,
                                      std::uint32_t at) {
    for (Scope* s = start; s != nullptr; s = s->parent) {
        const auto* decls = s->find_direct(name);
        if (decls) {
            for (const Declaration* d : *decls) {
                if (at && d->kind == DeclKind::Variable && d->ast_node
                    && d->ast_node->tu_order > at
                    && scope_pred::is_function_local(s)) {
                    continue;   // declared after the lambda
                }
                // #1902 — a block scope also holds a NAMESPACE variable
                // under a block-scope `extern` (or using-) declaration:
                // the name is found here but the variable is no local,
                // so it is not captured — and it still hides whatever
                // the name means further out.
                if (d->kind == DeclKind::Variable
                    && ((scope_pred::is_function_local(s)
                         && (!d->owning_scope
                             || scope_pred::is_function_local(
                                    d->owning_scope)))
                         // An enclosing closure class's capture field
                         // is the enclosing frame's copy of an outer
                         // local — a lambda nested in `operator()`
                         // captures it the same way it would capture a
                         // plain local (the body reads it as a member
                         // of the enclosing closure).
                         || is_closure_class_scope(s))) {
                    return d;
                }
                // Hit a non-Variable or a wrong-scope match — name
                // is shadowed here, stop walking outward.
                return nullptr;
            }
        }
        // Stop at the next-enclosing function boundary so we don't
        // leak through nested lambdas — except where the enclosing
        // function's frame still reaches the name
        // (`enclosing_frame_reaches_outward`).
        if (s->parent && s->kind == ScopeKind::Function
            && s != start
            && !enclosing_frame_reaches_outward(*s)) return nullptr;
    }
    return nullptr;
}

// #3152 — a block-scope `static` / `thread_local` variable (not a
// block-scope `extern`, which `find_outer_local` never returns) whose
// innermost enclosing function scope is a real function's, not a
// lambda body's (`register_lambda_expr` opens that one on the
// LambdaExpr) nor a closure's `operator()`'s (the copy of such a body
// the default captures are expanded on again).
static bool static_local_of_function_body(const Declaration& d) {
    if (d.kind != DeclKind::Variable || !d.is_static_local) return false;
    for (const Scope* s = d.owning_scope; s; s = s->parent) {
        if (s->kind == ScopeKind::Block) continue;
        if (s->kind != ScopeKind::Function || !s->ast_node
            || s->ast_node->kind == NodeKind::LambdaExpr) {
            return false;
        }
        // ... nor the closure `operator()` that body is copied into.
        const Scope* up = s->parent;
        while (up && up->kind == ScopeKind::TemplateParams) up = up->parent;
        return !is_closure_class_scope(up);
    }
    return false;
}

// `[=]` / `[&]` default-capture expansion. Walks the lambda body to
// find every outer local referenced, then synthesizes an explicit
// `Capture` entry in the CaptureList AND a matching field VarDecl in
// the closure's ClassBody. The new field also registers a
// `Declaration` in the closure's class scope so subsequent body
// lookups (resolve_overloads etc.) find the field rather than the
// outer local. After expansion, the rest of `resolve_for_lambda`
// processes the now-explicit captures uniformly.
void expand_default_captures(Node& le, Node& classbody,
                                Scope* class_scope,
                                Scope* enclosing,
                                SymbolTable& st) {
    if (le.children.empty()) return;
    Node& caps = *le.children[0];
    if (caps.kind != NodeKind::CaptureList) return;
    const bool by_value = (caps.punct_id == PunctuatorId::Assign);
    const bool by_ref   = (caps.punct_id == PunctuatorId::Amp);
    if (!by_value && !by_ref) return;

    // The lambda's body sits as the last child of LambdaExpr.
    const Node* body = le.children.back().get();
    if (!body) return;

    // Collect candidate names from the body — per REFERENCE (#1976):
    // [expr.prim.lambda.capture]/7 captures an entity only when the
    // body names it, and a NameRef that a declaration of the body
    // itself hides (a `for (int q …)`, a local, a nested lambda's
    // parameter, a structured binding, a catch parameter …) names that
    // declaration, not the enclosing local.
    std::vector<FreeName> raw;
    collect_free_body_names(*body, raw);

    // Dedup + filter to outer locals. Skip names already explicitly
    // captured in THIS capture list; names that resolve to a class
    // member get no field of their own — they route through the
    // implicit `[this]` synthesized at the end instead. Names that are
    // already closure-class members are NOT skipped here: `lower_lambdas`
    // leaves one LambdaExpr copy per closure (the original in user
    // code and the deep copy inside the enclosing `operator()` body),
    // both keyed to the same closure class, so the second copy to be
    // expanded still needs its own Capture entries — only the field
    // synthesis below is deduplicated against the class scope.
    std::unordered_set<std::string_view> already;
    bool has_this_cap = false;
    for (const auto& c : caps.children) {
        if (!c) continue;
        if (c->keyword_id == KeywordId::This) {
            has_this_cap = true;   // `[=, this]` / `[=, *this]`
            continue;
        }
        if (c->children.empty()) continue;
        const Node* nm = c->children[0].get();
        // An explicit pack capture `a...` holds its name under a
        // PackExpansion; without this look-through `[&, a...]` captured
        // the pack a second time from the default.
        if (nm && nm->kind == NodeKind::PackExpansion && !nm->children.empty())
            nm = nm->children[0].get();
        if (nm && nm->kind == NodeKind::NameRef) already.insert(nm->text);
    }
    // A name that this lambda binds as a parameter refers to the
    // parameter, never to an enclosing local.
    collect_param_names(le, already);

    // [expr.prim.lambda.capture]/7: inside a non-static member function
    // a bare member name (or an implicit-this member call, or `this`
    // itself) odr-uses `this`, and a `[=]`/`[&]` lambda captures it —
    // by POINTER in both cases ([expr.prim.lambda.capture]/8; `[=,
    // *this]` by value is a separate, explicit-only shape). The
    // enclosing class is whatever the scope chain says, so the decision
    // is only meaningful from the LambdaExpr copy that still sits in
    // user code; see `enclosing_user_class`.
    const Scope* user_class = enclosing_user_class(enclosing);
    // ... which is why the OTHER copy (the one `lower_lambdas` deep-
    // copied into the enclosing closure's `operator()`) reads the
    // verdict off the closure class instead: a `__this` field means a
    // sibling copy already synthesized the capture, and this copy needs
    // its own CaptureList entry because each copy drives the closure
    // construction at its own site (lower_expr.cpp fills the `__this`
    // slot from the capture list, forwarding the enclosing frame's
    // `__this` when the site is itself inside a closure). The field
    // itself is per-closure and must not be added twice.
    bool needs_this =
        !has_this_cap && find_capture_field(classbody, "__this") != nullptr;

    std::unordered_set<const Node*> of_unnamed_base;
    collect_members_of_unnamed_base(*body, user_class, enclosing, st, of_unnamed_base);

    std::vector<std::string_view> to_capture;
    std::unordered_set<std::string_view> seen;
    for (const auto& [nm, use] : raw) {
        if (already.count(nm) || seen.count(nm)) continue;
        const Declaration* outer =
            find_outer_local(nm, enclosing, le.tu_order);
        if (outer && names_only_an_operand(st, *outer, use, le.tu_order)) continue;
        seen.insert(nm);
        if (outer) {
            // #3152 — a block-scope `static` / `thread_local` variable
            // is not captured, `[=]` or `[&]` ([expr.prim.lambda.capture]
            // /7, /10: only automatic entities are): the body names the
            // variable itself (the lowering reaches its cell through
            // `static_local_vars_`), so `se = 5` assigns it and a read
            // after a later store sees the store. It still hides a
            // same-named member. Only a variable of a FUNCTION's body:
            // a lambda's body is lowered as a copy (its closure's
            // `operator()`) on several paths (a default argument, a
            // mem-initializer, a per-instance synthesis), so a static
            // there keeps the capture that reaches it on all of them.
            if (static_local_of_function_body(*outer)) continue;
            // A local (or an enclosing closure's capture field) wins
            // over a same-named member — it is what the name denotes.
            to_capture.push_back(nm);
            continue;
        }
        // The this-capture is a single yes/no for the whole lambda —
        // once it is settled the remaining non-locals prove nothing.
        if (has_this_cap || needs_this) continue;
        // Not a local: a member of the enclosing class captures `this`.
        // A STATIC member does not — it needs no object — and routing
        // it through `__this` would deref a null field in a static
        // member function.
        const Declaration* mem = class_member_decl(user_class, nm, st, definition_at(enclosing, st));
        if (mem ? !mem->is_static_member
                : (using_brings_member(user_class, nm) || instance_may_bring_member(enclosing, nm, st))
                    && !in_static_member_function(enclosing, user_class)) needs_this = true;
        if (std::any_of(of_unnamed_base.begin(), of_unnamed_base.end(), [name = nm](const Node* r) { return r->text == name; })
            && !in_static_member_function(enclosing, user_class)) needs_this = true;
    }
    if (!needs_this && !has_this_cap && user_class
        && (body_uses_this(*body)
            || (!in_static_member_function(enclosing, user_class)
                && body_names_object_member(*body, user_class, st)))) {
        needs_this = true;
    }

    if (to_capture.empty() && !needs_this) return;

    // Locate the operator() FuncDef so we know where to insert the
    // new field VarDecls — they must precede the operator() (which
    // sits last in the closure body).
    std::size_t insert_at = 0;
    for (std::size_t i = 0; i < classbody.children.size(); ++i) {
        if (classbody.children[i]
            && classbody.children[i]->kind == NodeKind::VarDecl) {
            insert_at = i + 1;
        } else {
            break;
        }
    }

    for (auto nm : to_capture) {
        // Synth Capture node for the LambdaExpr's CaptureList.
        auto cap = std::make_unique<Node>();
        cap->kind = NodeKind::Capture;
        cap->is_pack = by_ref;
        cap->start_loc = le.start_loc;
        cap->end_loc = le.start_loc;
        auto name_ref = std::make_unique<Node>();
        name_ref->kind = NodeKind::NameRef;
        name_ref->text = nm;
        name_ref->start_loc = le.start_loc;
        name_ref->end_loc = le.start_loc;
        // #1976 — the capture stands at the lambda's position: what it
        // names is decided by what is in scope THERE.
        name_ref->tu_order = le.tu_order;
        // A function parameter PACK named in the body (`[&] { return (0
        // + ... + a); }`) is captured element by element
        // ([expr.prim.lambda.capture]/7 names the pack's elements), as
        // the explicit `[a...]` capture is: synthesize that same shape —
        // `punct_id = Ellipsis` over a `PackExpansion` — so substitution
        // expands it and `synthesize_for_lambda` (instantiate_closures.cpp) gives
        // each instance's closure one field per element. Such a capture
        // has no field in the primary closure, as `[a...]` has none
        // (`build_capture_field`); a plain `a` capture used to get one
        // `auto` field that no instance could type or fill — an
        // untyped `operator()` for a non-empty pack and "closure
        // capture 'a': no enclosing variable" for an empty one.
        const Declaration* outer = find_outer_local(nm, enclosing, le.tu_order);
        if (outer && outer->ast_node
            && ((outer->ast_node->kind == NodeKind::ParamDecl && outer->ast_node->is_pack)
                || (outer->ast_node->kind == NodeKind::Capture    // `[... a = f(x)]`
                    && outer->ast_node->punct_id == PunctuatorId::Ellipsis))) {
            cap->punct_id = PunctuatorId::Ellipsis;
            auto pe = std::make_unique<Node>();
            pe->kind = NodeKind::PackExpansion;
            pe->start_loc = le.start_loc;
            pe->end_loc = le.start_loc;
            pe->tu_order = le.tu_order;
            pe->children.push_back(std::move(name_ref));
            cap->children.push_back(std::move(pe));
            caps.children.push_back(std::move(cap));
            continue;
        }
        cap->children.push_back(std::move(name_ref));
        caps.children.push_back(std::move(cap));

        // The other LambdaExpr copy for this closure may already have
        // synthesized the field; the Capture entry above still had to
        // be added, but the field must not be duplicated.
        if (class_scope && class_scope->by_name.count(nm)) continue;

        // Synth VarDecl field: (`(Ref?)auto, NameRef`).
        auto auto_t = std::make_unique<Node>();
        auto_t->kind = NodeKind::BuiltinType;
        auto_t->keyword_id = KeywordId::Auto;
        auto_t->start_loc = le.start_loc;
        auto_t->end_loc = le.start_loc;
        NodePtr type_slot;
        if (by_ref) {
            auto rt = std::make_unique<Node>();
            rt->kind = NodeKind::ReferenceType;
            rt->punct_id = PunctuatorId::Amp;  // #1227 — `[&x]` is `T&`
            rt->start_loc = le.start_loc;
            rt->end_loc = le.start_loc;
            rt->children.push_back(std::move(auto_t));
            type_slot = std::move(rt);
        } else {
            type_slot = std::move(auto_t);
        }
        auto field_name = std::make_unique<Node>();
        field_name->kind = NodeKind::NameRef;
        field_name->text = nm;
        field_name->start_loc = le.start_loc;
        field_name->end_loc = le.start_loc;
        auto vd = std::make_unique<Node>();
        vd->kind = NodeKind::VarDecl;
        vd->start_loc = le.start_loc;
        vd->end_loc = le.start_loc;
        vd->children.push_back(std::move(type_slot));
        vd->children.push_back(std::move(field_name));

        // Register a Declaration so closure-scope lookups for `nm`
        // find the field before the outer local.
        if (class_scope) {
            st.make_declaration(nm, DeclKind::Variable, class_scope, vd.get());
        }
        classbody.children.insert(
            classbody.children.begin() + insert_at, std::move(vd));
        ++insert_at;
    }

    if (!needs_this) return;

    // Implicit this-capture. Synthesize exactly what an explicit
    // `[this]` produces so everything downstream — the `__this` field
    // typing and the `operator()` body rewrite in `resolve_for_lambda`,
    // the `Construct` slot in lower_expr.cpp — runs unchanged: a
    // childless `Capture` with `keyword_id == This` (and `is_pack`
    // false, which on a this-capture means `[this]` rather than
    // `[*this]`).
    //
    // Position matters: lower_expr.cpp fills the closure's fields from
    // the capture list POSITIONALLY, and the two LambdaExpr copies of a
    // nested closure expand independently — the field list is built by
    // whichever copy ran first, then extended by the second. Putting
    // BOTH the entry and the field first keeps every copy's list
    // aligned with the shared field order, and matches where
    // `lower_lambdas` puts them for an explicitly written `[this]`
    // (which is always the first capture the user can spell before a
    // default one is expanded).
    auto this_cap = std::make_unique<Node>();
    this_cap->kind = NodeKind::Capture;
    this_cap->keyword_id = KeywordId::This;
    this_cap->is_pack = false;
    this_cap->start_loc = le.start_loc;
    this_cap->end_loc = le.start_loc;
    caps.children.insert(caps.children.begin(), std::move(this_cap));

    // One field per closure, one Capture entry per LambdaExpr copy.
    if (find_capture_field(classbody, "__this")) return;

    auto this_type = std::make_unique<Node>();
    this_type->kind = NodeKind::BuiltinType;
    this_type->keyword_id = KeywordId::Auto;
    this_type->start_loc = le.start_loc;
    this_type->end_loc = le.start_loc;
    auto this_name = std::make_unique<Node>();
    this_name->kind = NodeKind::NameRef;
    this_name->text = "__this";
    this_name->start_loc = le.start_loc;
    this_name->end_loc = le.start_loc;
    auto this_field = std::make_unique<Node>();
    this_field->kind = NodeKind::VarDecl;
    this_field->start_loc = le.start_loc;
    this_field->end_loc = le.start_loc;
    this_field->children.push_back(std::move(this_type));
    this_field->children.push_back(std::move(this_name));
    if (class_scope) {
        st.make_declaration("__this", DeclKind::Variable, class_scope,
                             this_field.get());
    }
    classbody.children.insert(classbody.children.begin(),
                               std::move(this_field));
}

std::string_view capture_field_name(const Node& cap);

// #1516 — put this LambdaExpr copy's CaptureList into the closure's
// FIELD order.
//
// The field list is the layout every consumer reads POSITIONALLY:
// lower_expr.cpp fills the closure `Construct`'s i-th child from the
// i-th capture entry, and `resolve_captures_for_lambda` below pairs
// capture N with field N. `lower_lambdas` leaves one LambdaExpr copy
// per nesting level (the original in user code, plus one inside each
// enclosing closure's `operator()`), each of which expands its own
// default captures independently — and `find_outer_local` stops at the
// enclosing lambda's function boundary, so a copy sees only the names
// ITS scope reaches. With THREE nested `[&]`s the user-code copy of the
// middle lambda saw only `tv` and built the fields `[tv, anchor]`,
// while the live copy inside the outer closure saw both and listed
// `[anchor, tv]`: field `tv` was then constructed from `anchor`'s value
// and `tv->id` read a `Node` ("member is not a data field").
//
// Sorting each copy's list into field order makes the two agree by
// construction, for every copy and every later extension of the field
// list. Only the all-plain shape is touched: a pack capture owns N
// fields and a non-NameRef name child owns none, so neither has a
// single field index to sort on — one of those and the list is left
// exactly as it was.
void align_captures_to_fields(Node& le, const Node& classbody) {
    if (le.children.empty() || !le.children[0]) return;
    Node& caps = *le.children[0];
    if (caps.kind != NodeKind::CaptureList) return;
    if (caps.children.size() < 2) return;

    std::unordered_map<std::string_view, std::size_t> field_index;
    std::size_t idx = 0;
    for (const auto& c : classbody.children) {
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (c->children.size() < 2 || !c->children[1]) continue;
        const Node& nm = *c->children[1];
        if (nm.kind != NodeKind::NameRef) continue;
        field_index.emplace(nm.text, idx++);
    }

    std::vector<std::size_t> keys;
    keys.reserve(caps.children.size());
    std::unordered_set<std::size_t> seen_keys;
    for (const auto& cap_ptr : caps.children) {
        if (!cap_ptr) return;
        const Node& cap = *cap_ptr;
        if (cap.punct_id == PunctuatorId::Ellipsis) return;  // pack
        std::string_view nm = capture_field_name(cap);
        if (nm.empty()) return;
        auto it = field_index.find(nm);
        if (it == field_index.end()) return;
        if (!seen_keys.insert(it->second).second) return;    // duplicate
        keys.push_back(it->second);
    }
    if (std::is_sorted(keys.begin(), keys.end())) return;

    std::vector<std::size_t> order(keys.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(),
              [&](std::size_t a, std::size_t b) {
                  return keys[a] < keys[b];
              });
    std::vector<NodePtr> sorted;
    sorted.reserve(order.size());
    for (std::size_t i : order) sorted.push_back(std::move(caps.children[i]));
    caps.children = std::move(sorted);
}

// Resolve this lambda's default-capture markers (`[=]`, `[&]`) into
// explicit capture entries + closure fields. Runs as its own pass
// (see `bind_capture_types`) so that a lambda nested in another
// lambda's `operator()` is expanded only after the enclosing lambda's
// capture fields exist.
void expand_for_lambda(Node& le, Node& root, Scope* enclosing,
                        SymbolTable& st) {
    if (le.text.empty()) return;
    if (le.children.empty()
        || le.children[0]->kind != NodeKind::CaptureList) return;

    Node* closure = find_closure_class(root, le.text);
    if (!closure || closure->children.size() < 2) return;
    Node& classbody = *closure->children[1];
    if (classbody.kind != NodeKind::ClassBody) return;

    expand_default_captures(le, classbody, st.scope_for(closure),
                             enclosing, st);
    align_captures_to_fields(le, classbody);
}

// Wave d13 residue — the `this` a lambda written at `scope` captures
// (`[this]`, `[&]` / `[=]` implicitly) points to a `const` object
// because the nearest enclosing lambda capturing `*this` has a const
// call operator: inside it `this` is the address of that closure's
// copy, a member read through the operator's const `this`
// ([expr.prim.lambda.closure]/12, [expr.prim.lambda.capture]/11), so
// `[*this] { [&] { g(m); } }` calls `g(const int&)` in a non-const
// member function too. A lambda capturing the pointer (`[this]`, `[=]`,
// `[&]`) passes the question outward. No: a `mutable` `[*this]` (its
// copy keeps the member function's cv, which `infer_this_type` already
// gives), the first real function, or a class.
bool this_capture_points_to_const_copy(const Scope* scope, Node& root) {
    for (const Scope* s = scope; s; s = s->parent) {
        if (s->kind == ScopeKind::Class) return false;
        if (s->kind != ScopeKind::Function) continue;
        const Node* fn = s->ast_node;
        if (!fn || fn->kind != NodeKind::LambdaExpr) return false;
        if (fn->children.empty() || !fn->children[0]
            || fn->children[0]->kind != NodeKind::CaptureList) {
            return false;
        }
        for (const auto& c : fn->children[0]->children) {
            if (!c || c->kind != NodeKind::Capture
                || c->keyword_id != KeywordId::This || !c->is_pack) {
                continue;
            }
            Node* closure =
                fn->text.empty() ? nullptr : find_closure_class(root, fn->text);
            if (!closure || closure->children.size() < 2
                || !closure->children[1]
                || closure->children[1]->kind != NodeKind::ClassBody) {
                return false;
            }
            const Node* op = find_operator_def(*closure->children[1]);
            return op && op->keyword_id == KeywordId::Const;
        }
    }
    return false;
}

// `ptr` (a `PointerType`) with its pointee made `const` unless some
// qualifier on it already is.
void const_qualify_pointee(Node& ptr) {
    if (ptr.kind != NodeKind::PointerType || ptr.children.empty()
        || !ptr.children[0]) {
        return;
    }
    for (const Node* q = ptr.children[0].get();
         q && q->kind == NodeKind::QualifiedType;
         q = q->children.empty() ? nullptr : q->children[0].get()) {
        if (q->keyword_id == KeywordId::Const) return;
    }
    auto q = std::make_unique<Node>();
    q->kind = NodeKind::QualifiedType;
    q->keyword_id = KeywordId::Const;
    q->start_loc = ptr.children[0]->start_loc;
    q->end_loc = ptr.children[0]->end_loc;
    q->children.push_back(std::move(ptr.children[0]));
    ptr.children[0] = std::move(q);
}

// Wave d13 residue — a by-REFERENCE capture of `name` (`[&e]`, or `e`
// through `[&]`) of a lambda written at `enclosing` refers to a `const`
// object when `name` there denotes the by-copy capture of an enclosing
// lambda whose `operator()` is const (not `mutable`): an id-expression
// naming a by-copy capture is the closure's member, read through the
// call operator's `this` ([expr.prim.lambda.capture]/11,
// [expr.prim.lambda.closure]/6), so `[e] { [&] { g(e); } }` calls
// `g(const int&)`. The walk goes out from `enclosing` to the scope
// declaring `outer_d`: the nearest lambda capturing `name` BY COPY
// (explicitly or by `[=]`) decides by its operator's `const`, one
// capturing it by reference hands the question outward. Reaching a
// real function first, `name` is the variable itself — unless it is a
// non-reference field of a closure, which is how the copy of a nested
// LambdaExpr inside an enclosing closure's hoisted `operator()` sees
// the enclosing by-copy capture: then that function's `const` decides.
// The walk ends with the scope declaring it, which for an init-capture is
// that of its lambda.
//
// `by_copy`: does a by-COPY capture there have a `const` member? The type of
// a copy is that of the variable, which the closures around do not change
// (`[e] { [=]() mutable { g(e); } }` calls `g(int&)`), unless one of them
// captured it by reference: a reference to a `const` object makes a `const`
// copy, and so do the copies of that copy.
bool capture_names_const_copy(std::string_view name, bool by_copy,
                              const Declaration* outer_d,
                              const Scope* enclosing, Node& root) {
    // Only what a lambda can capture is ever a by-copy capture: a
    // variable of automatic storage duration ([expr.prim.lambda.capture]/7
    // — a local, a parameter, a structured binding), or the closure field
    // a hoisted `operator()` sees (the real-function arm below). A
    // `static` / `thread_local` / block-scope `extern` local, a
    // namespace-scope variable and a class member are named directly
    // even under `[=]`, so `[=] { [&] { g(se); } }` with a `static int
    // se` calls `g(int&)`.
    if (!outer_d || outer_d->kind != DeclKind::Variable
        || !outer_d->owning_scope) {
        return false;
    }
    const Scope* os = outer_d->owning_scope;
    const bool automatic = (os->kind == ScopeKind::Function
                            || os->kind == ScopeKind::Block)
        && !outer_d->is_static_local;
    const bool closure_field = os->kind == ScopeKind::Class
        && os->ast_node && is_closure_class_decl(*os->ast_node)
        && !outer_d->is_static_member;
    if (!automatic && !closure_field) return false;
    const bool init_capture = outer_d->ast_node && outer_d->ast_node->kind == NodeKind::Capture;
    const Scope* stop = init_capture ? os->parent : os;
    for (const Scope* s = enclosing; s && s != stop; s = s->parent) {
        if (s->kind != ScopeKind::Function) continue;
        const Node* fn = s->ast_node;
        if (fn && fn->kind == NodeKind::LambdaExpr && !fn->text.empty()
            && !fn->children.empty() && fn->children[0]
            && fn->children[0]->kind == NodeKind::CaptureList) {
            const Node& caps = *fn->children[0];
            int how = 0;  // 1: by copy, 2: by reference
            for (const auto& c : caps.children) {
                if (!c || c->kind != NodeKind::Capture
                    || c->keyword_id == KeywordId::This
                    || c->children.empty() || !c->children[0]
                    || c->children[0]->kind != NodeKind::NameRef
                    || c->children[0]->text != name) {
                    continue;
                }
                how = c->is_pack ? 2 : 1;
                break;
            }
            if (how == 0) {
                how = caps.punct_id == PunctuatorId::Assign ? 1
                    : caps.punct_id == PunctuatorId::Amp ? 2 : 0;
            }
            if (how == 2) by_copy = false;
            if (how != 1) continue;
            Node* closure = find_closure_class(root, fn->text);
            if (!closure || closure->children.size() < 2
                || !closure->children[1]
                || closure->children[1]->kind != NodeKind::ClassBody) {
                return false;
            }
            const Node* op = find_operator_def(*closure->children[1]);
            if (!by_copy && op && op->keyword_id == KeywordId::Const) return true;
            by_copy = true;
            continue;
        }
        // A real function: `name` is a closure's by-copy field only in
        // a hoisted `operator()`, whose `const` then decides.
        if (!fn || fn->kind != NodeKind::FuncDef || !outer_d
            || outer_d->kind != DeclKind::Variable
            || outer_d->is_static_member || outer_d->is_mutable_member
            || !outer_d->owning_scope
            || outer_d->owning_scope->kind != ScopeKind::Class
            || !outer_d->owning_scope->ast_node
            || !is_closure_class_decl(*outer_d->owning_scope->ast_node)) {
            return false;
        }
        const Node* field = outer_d->ast_node;
        if (!field || field->kind != NodeKind::VarDecl
            || field->children.empty() || !field->children[0]
            || field->children[0]->kind == NodeKind::ReferenceType) {
            return false;
        }
        return !by_copy && fn->keyword_id == KeywordId::Const;
    }
    return false;
}

// A copy of `t` const-qualified at the top (`t` itself when it already
// is), kept alive in `own`.
const Node* const_qualified_copy(const Node* t, NodePtr& own) {
    if (!t || (t->kind == NodeKind::QualifiedType
               && t->keyword_id == KeywordId::Const)) {
        return t;
    }
    own = std::make_unique<Node>();
    own->kind = NodeKind::QualifiedType;
    own->keyword_id = KeywordId::Const;
    own->start_loc = t->start_loc;
    own->end_loc = t->end_loc;
    own->children.push_back(deep_copy(*t));
    return own.get();
}

// Name of the closure field `lower_lambdas` synthesises for `cap`, or
// an empty view when the capture gets no field (a pack expansion, or
// any other non-NameRef name child).
std::string_view capture_field_name(const Node& cap) {
    if (cap.keyword_id == KeywordId::This) return "__this";
    if (cap.children.empty()) return {};
    const Node& nm = *cap.children[0];
    if (nm.kind != NodeKind::NameRef) return {};
    return nm.text;
}

void resolve_for_lambda(Node& le, Node& root, Scope* enclosing,
                         SymbolTable& st) {
    if (le.text.empty()) return;
    if (le.children.empty()
        || le.children[0]->kind != NodeKind::CaptureList) return;

    Node* closure = find_closure_class(root, le.text);
    if (!closure || closure->children.size() < 2) return;
    Node& classbody = *closure->children[1];
    if (classbody.kind != NodeKind::ClassBody) return;

    const Node& caps = *le.children[0];

    // Track whether `[this]` / `[*this]` is in the capture list —
    // only then is body rewriting necessary, and the inner `__this`
    // field exists.
    bool has_this_cap = false;
    bool star_this_cap = false;
    for (const auto& cap_ptr : caps.children) {
        if (cap_ptr->keyword_id == KeywordId::This) {
            has_this_cap = true;
            star_this_cap = cap_ptr->is_pack;
            break;
        }
    }
    // Null when this copy of the LambdaExpr lives inside the ENCLOSING
    // closure's `operator()` (nested lambda): the only class above it
    // there is that closure, whose members are the enclosing lambda's
    // capture fields — not the members `__this` points at. Typing and
    // rewriting from that copy would both be wrong, and the `[this]`
    // rewrite is not idempotent, so the sibling copy in user code
    // (walked later — closures are hoisted ahead of the code they came
    // from) is the one and only copy that performs them.
    const Scope* outer_class_scope = enclosing_user_class(enclosing);

    // Pair each capture with its field BY NAME. Position is not a
    // reliable key: `build_capture_field` emits no field for a capture
    // whose name child is not a plain NameRef (a pack expansion,
    // `[xs...]`), so a positional walk shifts every later capture onto
    // the wrong field — `[xs..., y]` would pair `xs...` with the field
    // for `y` and leave `y`'s type stuck at `auto`. Field names are
    // copied verbatim from the capture (`__this` for `[this]`), so the
    // name is an exact key.
    for (const auto& cap_ptr : caps.children) {
        const Node& cap = *cap_ptr;
        Node* field_p = find_capture_field(classbody,
                                            capture_field_name(cap));
        if (!field_p) continue;
        Node& field = *field_p;
        // `[this]` / `[*this]` capture: resolve the `__this` field's
        // type to the closest enclosing Class scope. The two shapes
        // differ in the field's value category:
        //   `[this]`  → `EnclosingClass* __this;`  (pointer)
        //   `[*this]` → `EnclosingClass  __this;`  (value-copy of
        //                                          the object;
        //                                          C++17)
        // Distinguished by `cap.is_pack` — the parser sets it to
        // true for the `*this` form so we can route here without
        // a separate keyword_id.
        if (cap.keyword_id == KeywordId::This) {
            // Same single-copy rule as above: only the copy that still
            // sees a user class may type the field (from the other one
            // `cls` would be the enclosing closure class).
            const Scope* cls = enclosing_user_class(enclosing);
            if (!cls || !cls->ast_node) continue;
            const Node& cls_ast = *cls->ast_node;
            if (cls_ast.kind != NodeKind::ClassDecl
                || cls_ast.children.empty()) continue;
            const Node& cls_name = *cls_ast.children[0];
            if (cls_name.kind != NodeKind::NameRef) continue;
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = cls_name.text;
            name->tu_index = cls_name.tu_index;
            name->start_loc = field.start_loc;
            name->end_loc = field.end_loc;
            if (cap.is_pack) {
                // `[*this]` — store the object by value: a `const T` in a
                // const member function (`star_this_capture_type`).
                name = star_this_capture_type(std::move(name), cap, enclosing);
                field.children[0] = std::move(name);
            } else {
                // #2195: the captured pointer retains the enclosing
                // member's cv, independently of lambda mutability.
                if (NodePtr ptr = infer_this_type(cap, enclosing)) {
                    if (this_capture_points_to_const_copy(enclosing, root))
                        const_qualify_pointee(*ptr);
                    field.children[0] = std::move(ptr);
                }
            }
            continue;
        }
        if (cap.children.empty()) continue;
        // Init-captures keep their initializer — let M5 resolve auto.
        if (cap.children.size() >= 2) continue;
        // Plain capture: look up the captured name in the enclosing
        // scope and splice its type into the field.
        const Node& cap_name = *cap.children[0];
        if (cap_name.kind != NodeKind::NameRef) continue;
        const Declaration* outer_d = nullptr;
        const Node* outer_t = outer_type_for_name(
            cap_name.text, enclosing, st, cap_name.tu_order, &outer_d);
        if (!outer_t) continue;
        NodePtr adjusted_param_t;
        outer_t = adjust_captured_param_type(outer_d, outer_t,
                                             adjusted_param_t, st,
                                             enclosing);
        // A capture names the ENTITY, not the reference that denotes
        // it: for a captured variable of reference type the closure
        // member's type is the REFERENCED type for a by-copy capture,
        // and a reference to the same object for a by-reference one
        // ([expr.prim.lambda.capture]/10 — a reference to a reference
        // does not exist). Splicing the declared type node verbatim
        // gave `[r]` a `T&` field (aliasing the referent instead of
        // copying it: no copy constructor ran and the copy was never
        // destroyed) and `[&r]` a `ReferenceType(ReferenceType(T))`
        // field. Peel the outer reference once so both shapes are
        // built from the referent type. #395.
        const NodePtr by_decltype = declared_by_decltype(*outer_t, outer_d, st, false);
        if (by_decltype) outer_t = by_decltype.get();
        note_captured_as(field, *outer_t, outer_d);
        if (outer_t->kind == NodeKind::ReferenceType
            && !outer_t->children.empty() && outer_t->children[0]
            // The copy of a reference to a function refers to it, too.
            && (cap.is_pack || outer_t->children[0]->kind != NodeKind::FunctionType)) {
            outer_t = outer_t->children[0].get();
        }
        // #3031 — the entity's type: a constexpr variable is const, so
        // `[&]` over it is a `const T&` member, never a writable alias.
        NodePtr constexpr_t;
        if (outer_d && outer_d->is_constexpr && !is_auto_builtin(*outer_t)) {
            constexpr_t = deep_copy(*outer_t);
            qualify_constexpr_object(constexpr_t, *outer_d, st, enclosing,
                                     nullptr);
            outer_t = constexpr_t.get();
        }
        NodePtr const_copy_t;
        if (field.children[0] && !is_auto_builtin(*outer_t)
            && capture_names_const_copy(cap_name.text,
                                        field.children[0]->kind != NodeKind::ReferenceType,
                                        outer_d, enclosing, root)) {
            outer_t = const_qualified_copy(outer_t, const_copy_t);
            if (const_copy_t) field.captured_const_added = true;
        }
        Node& field_type = *field.children[0];
        if (is_auto_builtin(field_type)) {
            field.children[0] = deep_copy(*outer_t);
        } else {
            splice_capture_type(field_type, *outer_t);
        }
        // The copy has just left the scope it was written in — pin
        // what only that scope could resolve (#917, see
        // `pin_local_type_names`). `enclosing` is the lambda's own
        // scope, so this is the last point where a function-local
        // class named in the captured variable's type is visible.
        if (field.children[0]) {
            pin_local_type_names(*field.children[0], enclosing, st);
        }
    }

    // #1296 — the SAME hoist, the other half of the closure's
    // signature. `build_closure_class` deep-copies the lambda's
    // ParamList and its trailing return type into the synth
    // `operator()`, and that copy is parked at namespace scope with
    // the class. A parameter (or return) type naming a FUNCTION-LOCAL
    // class (`[](Local& l)`, overload_candidates.cpp's `[](Candidate& c)`) or a
    // NESTED type of the enclosing class spelled unqualified
    // (`[](Ctx& c)`) is unreachable from there, so it stayed
    // unresolved for every later pass and lowered to `(Param l
    // (Reference ?))` — every `l.member` inside the body then a
    // Placeholder "member-access on non-class type".
    //
    // Same fix, same instant, same helper as the capture fields
    // above: `enclosing` is the lambda's own scope, the last point
    // where those names mean what the user wrote. Only the TYPE slot
    // of each ParamDecl is pinned — a parameter NAME that happens to
    // spell a local class must stay a parameter, and a default
    // argument is an expression the ordinary passes own.
    if (Node* op_def = find_operator_def(classbody)) {
        if (op_def->children.size() >= 3) {
            std::unordered_set<std::string_view> own_tparams;
            collect_closure_tparam_names(classbody, own_tparams);
            if (op_def->children[0]) {
                pin_local_type_names(*op_def->children[0], enclosing, st,
                                     &own_tparams);
            }
            if (op_def->children[2]
                && op_def->children[2]->kind == NodeKind::ParamList) {
                for (auto& pd : op_def->children[2]->children) {
                    if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                    if (pd->children.empty() || !pd->children[0]) continue;
                    pin_local_type_names(*pd->children[0], enclosing, st,
                                         &own_tparams);
                }
            }
        }
    }

    // Body rewrites. Both route a reference to an outer-class member
    // that the hoisted closure body can no longer resolve on its own,
    // and both may only run from the copy that still sees the user
    // class (`outer_class_scope`, see above):
    //
    //   STATIC member  → `Cls::member`            (always, #857)
    //   member         → `this->__this->member`   (`[this]` capture)
    //   this           → `this->__this`           (`[this]` capture)
    //   this->member   → `this->__this->member`   (`[this]` capture)
    //
    // The static pass runs first and leaves QualifiedNames behind,
    // which `BodyRewriter` skips — so no reference is touched twice.
    if (outer_class_scope) {
        if (Node* op_def = find_operator_def(classbody)) {
            // The body, and the noexcept-specifier and the requires-clause behind it.
            for (std::size_t k = 3; k < op_def->children.size(); ++k) {
                if (!op_def->children[k]) continue;
                rewrite_closure_member_refs(outer_class_scope,
                                            op_def->children[2].get(),
                                            classbody,
                                            op_def->children[k],
                                            /*qualify_statics=*/true,
                                            has_this_cap, star_this_cap,
                                            nullptr, enclosing, le, st);
            }
        }
    }
}

}  // namespace

// The body rewrites of a closure's `operator()` (see the table in
// `resolve_for_lambda`), shared by the PRIMARY closure (above) and the
// PER-INSTANCE closure `synthesize_for_lambda` builds inside a template
// instance (instantiate_closures.cpp, #870) — ONE `BodyRewriter`, two callers.
//
// `params` is the call operator's ParamList (may be null), `classbody`
// the closure's ClassBody (its fields shadow same-named members).
// `qualify_statics` runs `StaticMemberQualifier` first; the instance
// route passes false, because its closure reaches the instance's
// object-free members through `Scope::lambda_enclosing` (#1397) and
// `build_class_path` could only spell the bare TEMPLATE name there —
// so object-free names are left alone by the rewriter instead
// (`BodyRewriter::leave_object_free`). `this_field_decl`, when set,
// pins every `__this` the rewrite introduces to that field.
//
// `site_scope` is the innermost scope the LambdaExpr `site` was written
// in (a block / function scope of the enclosing member function). Every
// name declared in the scopes from there up to — not including — the
// outer class scope, BEFORE the lambda ([basic.scope.pdecl]), hides a
// same-named member for an unqualified lookup from the lambda body
// ([basic.lookup.unqual]) whatever its kind: a local that needs a
// capture is already a capture field, but one that needs none (a
// `static` / `constexpr` local, a local enumerator, a local type or
// alias) is only found here.
namespace {
bool declared_before(const Declaration* d, const Node& site) {
    if (!d) return false;
    // All that a macro writes stands at one place: the order tells more, where both have one.
    if (d->ast_node && d->ast_node->tu_order && site.tu_order && d->ast_node->tu_index == site.tu_index)
        return d->ast_node->tu_order < site.tu_order;
    const SourceLocation& at = site.start_loc;
    const SourceLocation& l =
        d->ast_node ? d->ast_node->start_loc : d->location;
    return l.line < at.line || (l.line == at.line && l.column < at.column);
}

void collect_site_scope_names(const Scope* site_scope,
                               const Scope* outer_class_scope,
                               const Node& site,
                               std::unordered_set<std::string_view>& out) {
    for (const Scope* s = site_scope; s && s != outer_class_scope;
         s = s->parent) {
        if (s->kind == ScopeKind::Class || s->kind == ScopeKind::Namespace
            || s->kind == ScopeKind::Global) {
            break;
        }
        for (const auto& [name, decls] : s->by_name) {
            for (const Declaration* d : decls) {
                if (declared_before(d, site)) {
                    out.insert(name);
                    break;
                }
            }
        }
    }
}
}  // namespace

void rewrite_closure_member_refs(const Scope* outer_class_scope,
                                 const Node* params,
                                 const Node& classbody, NodePtr& body,
                                 bool qualify_statics, bool has_this_cap,
                                 bool star_this,
                                 const Declaration* this_field_decl,
                                 const Scope* site_scope,
                                 const Node& site, SymbolTable& st) {
    if (!outer_class_scope || !body) return;
    // The call operator's own parameters and body locals, plus the
    // closure's capture fields, plus every name the enclosing function
    // declared before the lambda (see above), shadow same-named outer
    // members — collect them so the rewrites leave those references
    // (and the declarations themselves) alone.
    std::unordered_set<std::string_view> shadowed;
    if (params) {
        collect_decl_names(*params, shadowed, /*descend_lambdas=*/false);
    }
    collect_closure_tparam_names(classbody, shadowed);
    collect_capture_field_names(classbody, shadowed);
    collect_site_scope_names(site_scope, outer_class_scope, site, shadowed);
    // The body's OWN declarations hide per reference (#870 r3).
    std::unordered_set<const Node*> shadowed_refs;
    collect_body_shadowed_refs(*body, shadowed_refs);
    const SymbolTable* const definition = definition_at(site_scope, st);
    MemberAmbiguity ambiguity{outer_class_scope, st, shadowed, shadowed_refs, definition};
    ambiguity.settle(body);
    if (ambiguity.changed) {
        shadowed_refs.clear();
        collect_body_shadowed_refs(*body, shadowed_refs);
    }

    if (qualify_statics) {
        std::vector<std::string_view> class_path;
        if (build_class_path(outer_class_scope, class_path)) {
            StaticMemberQualifier sq{outer_class_scope, &class_path,
                                     &shadowed, &shadowed_refs};
            sq.in_static_member = in_static_member_function(site_scope, outer_class_scope);
            sq.st = &st;
            sq.definition = definition;
            sq.rewrite(body);
        }
    }

    if (has_this_cap) {
        BodyRewriter rw{outer_class_scope, "__this", star_this, &shadowed};
        rw.leave_object_free = !qualify_statics;
        rw.this_field_decl = this_field_decl;
        rw.shadowed_refs = &shadowed_refs;
        std::unordered_set<const Node*> of_unnamed_base;
        collect_members_of_unnamed_base(*body, outer_class_scope, const_cast<Scope*>(site_scope), st, of_unnamed_base);
        rw.of_unnamed_base = &of_unnamed_base;
        rw.st = &st;
        rw.definition = definition;
        rw.rewrite(body);
    }
}

namespace {

// `defer_closures` non-null = the user-code leg of pass 1: a hoisted
// closure class met on the way is recorded instead of walked, so the
// caller can replay them after all user code (see `bind_capture_types`).
// Null = the replay leg, which walks the closure body normally.
void expand_walk(Node& n, Node& root, Scope* current, SymbolTable& st,
                  std::vector<Node*>* defer_closures) {
    if (defer_closures && is_closure_class_decl(n)) {
        defer_closures->push_back(&n);
        return;
    }
    if (n.kind == NodeKind::LambdaExpr) {
        expand_for_lambda(n, root, current, st);
    }
    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    for (auto& c : n.children) {
        if (c) expand_walk(*c, root, child_scope, st, defer_closures);
    }
}

void walk(Node& n, Node& root, Scope* current, SymbolTable& st) {
    if (n.kind == NodeKind::LambdaExpr) {
        resolve_for_lambda(n, root, current, st);
    }
    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;
    for (auto& c : n.children) {
        if (c) walk(*c, root, child_scope, st);
    }
}

}  // namespace

void bind_capture_types(SymbolTable& st, Node& root) {
    const ClosureClassIndex index(root);
    struct BeforeInstantiation {
        explicit BeforeInstantiation(SymbolTable& st) { t_before_instantiation = &st; }
        ~BeforeInstantiation() { t_before_instantiation = nullptr; }
    } before_instantiation(st);
    // Pass 1 — default-capture expansion. `lower_lambdas` hoists each
    // closure class to the FRONT of its innermost enclosing namespace
    // body (Root when there is none), ahead of the user code the lambda
    // came from, and leaves one LambdaExpr copy in each place. A lambda
    // nested in another lambda's `operator()` can only be expanded once
    // the ENCLOSING lambda's capture fields exist, so visit user code
    // first (every outermost lambda lives there), then the closure
    // classes outermost-first — closures are numbered bottom-up, so
    // reverse declaration order is outermost-first. The collection walks
    // the whole tree rather than only `root.children`, because closures
    // parked inside a namespace would otherwise be expanded in plain
    // declaration order (i.e. innermost-first, and before the user code
    // they came from), which is exactly backwards.
    Scope* current = &st.root();
    if (Scope* s = st.scope_for(&root)) current = s;
    std::vector<Node*> closures;
    expand_walk(root, root, current, st, &closures);
    // Document order across containers reverses to outermost-first
    // within each container, which is all the contract needs — a
    // nested lambda always shares its parent's container.
    for (auto it = closures.rbegin(); it != closures.rend(); ++it) {
        expand_walk(**it, root, current, st, /*defer_closures=*/nullptr);
    }

    // Pass 2 — capture-field typing and `[this]` body rewriting, in
    // plain declaration order. Order matters here in the opposite
    // direction: the `[this]` rewrite of a nested closure's body must
    // run from the copy that still sees the user class (the one in the
    // enclosing closure's body sees only the closure), and rewriting
    // twice would produce `this->__this->__this->m`.
    walk(root, root, &st.root(), st);
}

namespace {

// Parallel-walk helper: copy `resolved_decl` from `src` onto `dst`
// for every NameRef whose text matches and whose corresponding slot
// in `dst` is currently unresolved. Skips nested LambdaExprs (those
// have their own pairing). The two trees are expected to be
// structurally identical (both produced by `deep_copy` of the same
// source expression).
void sync_resolved_decls(const Node& src, Node& dst) {
    if (src.kind == NodeKind::LambdaExpr || dst.kind == NodeKind::LambdaExpr) {
        return;
    }
    if (src.kind == NodeKind::NameRef && dst.kind == NodeKind::NameRef
        && src.text == dst.text && src.resolved_decl
        && !dst.resolved_decl) {
        dst.resolved_decl = src.resolved_decl;
    }
    const std::size_t n = std::min(src.children.size(), dst.children.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (src.children[i] && dst.children[i]) {
            sync_resolved_decls(*src.children[i], *dst.children[i]);
        }
    }
}

// #3088 r2 — `t` spells the `auto` placeholder somewhere: a non-answer.
bool spells_auto(const Node& t) {
    if (ast_helpers::is_auto_builtin(t)) return true;
    for (const auto& c : t.children) {
        if (c && spells_auto(*c)) return true;
    }
    return false;
}

// #3088 r2 — `t` const-qualified at the top (unchanged when it already is).
NodePtr const_qualified(NodePtr t) {
    if (!t || (t->kind == NodeKind::QualifiedType
               && t->keyword_id == KeywordId::Const)) {
        return t;
    }
    auto q = std::make_unique<Node>();
    q->kind = NodeKind::QualifiedType;
    q->keyword_id = KeywordId::Const;
    q->start_loc = t->start_loc;
    q->end_loc = t->end_loc;
    q->children.push_back(std::move(t));
    return q;
}

}  // namespace

// #3088 r2 — the init-capture initializer `init` (evaluated in
// `enclosing`) names a non-static, non-`mutable` data member through the
// implicit object of a `const` member function — a non-mutable closure's
// `operator()` included. The implicit `this` points to const there
// ([class.this]/1), so the member is a `const` lvalue ([expr.ref]/6.2):
// `[&b = m]` deduces `const int&` and a call `g(b)` picks
// `g(const int&)`. Only the FIRST enclosing function scope decides (a
// lambda's own scope — a LambdaExpr — answers no: its members are read
// through a capture).
//
// Wave d13 residue — a LAMBDA between the two reads the member through
// its own `this` capture: `[this]` (or `[=]` / `[&]`) copies the
// enclosing function's pointer, so the search goes on outward
// (`[this] { [&b = m] … }` in a `const` member function binds
// `const int&`); `[*this]` copies the object, which is const when that
// lambda's `operator()` is (else its type, a copy of `*this`, keeps the
// enclosing function's cv — the search goes on).
bool names_member_of_const_object(const Node& init, const Scope* enclosing,
                                  Node& root) {
    const Node* e = &init;
    while (e->kind == NodeKind::ParenExpr && !e->children.empty()
           && e->children[0]) {
        e = e->children[0].get();
    }
    if (e->kind != NodeKind::NameRef || !e->resolved_decl) return false;
    const Declaration* d = e->resolved_decl;
    if (d->kind != DeclKind::Variable || d->is_static_member
        || d->is_mutable_member || !d->owning_scope
        || d->owning_scope->kind != ScopeKind::Class) {
        return false;
    }
    for (const Scope* s = enclosing; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        if (s->kind != ScopeKind::Function) continue;
        const Node* fn = s->ast_node;
        // The call operator of an enclosing lambda, whose closure has the same capture as a member.
        if (const Scope* const closure = s->parent; closure && closure->lambda_enclosing && fn) {
            const auto* const self = closure->find_direct("__this");
            const Node* const held = self && !self->empty() ? self->front()->ast_node.get() : nullptr;
            if (held && !held->children.empty() && held->children[0]
                && held->children[0]->kind != NodeKind::PointerType && fn->keyword_id == KeywordId::Const)
                return true;
            continue;
        }
        if (fn && fn->kind == NodeKind::LambdaExpr && !fn->children.empty()
            && fn->children[0]
            && fn->children[0]->kind == NodeKind::CaptureList) {
            for (const auto& c : fn->children[0]->children) {
                if (!c || c->keyword_id != KeywordId::This || !c->is_pack)
                    continue;
                Node* closure = fn->text.empty()
                    ? nullptr : find_closure_class(root, fn->text);
                if (!closure || closure->children.size() < 2
                    || !closure->children[1]
                    || closure->children[1]->kind != NodeKind::ClassBody)
                    return false;
                const Node* op = find_operator_def(*closure->children[1]);
                if (op && op->keyword_id == KeywordId::Const) return true;
            }
            continue;
        }
        return fn && fn->kind == NodeKind::FuncDef
            && fn->keyword_id == KeywordId::Const;
    }
    return false;
}

namespace {

// Types the member `field` of the closure class `classbody` that the init-capture
// `cap` of `le` declares, and the variable of that name in the lambda's scope.
void type_init_capture(const Node& le, Node& cap, Node& field, Node& classbody,
                       Node& root, Scope* enclosing, SymbolTable& st) {
    // Infer the field's type from the LAMBDA's CaptureList init
    // expression, using the LAMBDA'S enclosing scope (where the
    // outer locals referenced in the init are visible). The
    // closure-class side can't do this on its own — the class is
    // hoisted out to its enclosing namespace (Root when there is
    // none) and its scope chain doesn't include the defining
    // function's locals. Splice the inferred type into
    // the field if it's still auto-shaped or a stale dependent
    // pin from an earlier `resolve_auto` pass.
    bool member_of_const_object = false;
    const long guesses = undecided_alias_pick_count();
    NodePtr inferred = infer_type(*cap.children[1], st, enclosing);
    // `const auto& p` that no pass has typed yet says nothing: `[&q = p]` waits.
    if (inferred && spells_auto(*inferred)) inferred = nullptr;
    if (inferred) {
        // `remove_reference_t<F&>&&` of `std::move(f)`, as `resolve_var_decl`.
        reduce_inferred_alias_ids(inferred, st);
    }
    // `[c = a.v]` where the class of `a` is a guess waits, as `auto c = a.v;` does.
    if (inferred && undecided_alias_pick_count() != guesses && st.instance_registry() && !st.instance_registry()->arguments_are_final()) {
        st.instance_registry()->note_argument_without_verdict();
        inferred = nullptr;
    }
    if (inferred) {
        // Reference init-captures preserve the referent's cv/array
        // type; value init-captures deduce exactly like bare auto.
        if (inferred->kind == NodeKind::ReferenceType
            && !inferred->children.empty()) {
            hoist_child(inferred, 0);
        } else if (names_member_of_const_object(*cap.children[1],
                                                   enclosing, root)) {
            // #3088 r2 — a member read through a const `this`
            // (a reference member is not: the branch above).
            inferred = const_qualified(std::move(inferred));
            member_of_const_object = true;
        }
        Node& field_type = *field.children[0];
        const bool is_auto =
            field_type.kind == NodeKind::BuiltinType
            && field_type.keyword_id == KeywordId::Auto;
        const bool is_ref_auto =
            field_type.kind == NodeKind::ReferenceType
            && !field_type.children.empty()
            && field_type.children[0]->kind == NodeKind::BuiltinType
            && field_type.children[0]->keyword_id == KeywordId::Auto;
        const bool is_dep_name =
            field_type.kind == NodeKind::NameRef
            && field_type.is_dependent;
        if (is_auto || is_dep_name) {
            field.children[0] = decay_auto_inference(std::move(inferred));
        } else if (is_ref_auto) {
            field.children[0]->children[0] = std::move(inferred);
        } else if (member_of_const_object
                   && field_type.kind == NodeKind::ReferenceType
                   && !field_type.children.empty()
                   && field_type.children[0]
                   && !spells_auto(*field_type.children[0])) {
            // #3088 r2 — `resolve_auto` deduced the hoisted field
            // (`auto& b = m;` in the closure class) before this sync,
            // from the member's declared type alone: the const of
            // the enclosing member function's `this` is only known
            // here. An init-capture's type is always deduced, so the
            // referent gains it (`int&` -> `const int&`).
            field_type.children[0] =
                const_qualified(std::move(field_type.children[0]));
        }
    }
    // #3088 — the init-capture also DECLARES a variable in the
    // lambda's scope ([expr.prim.lambda.capture]/6): scope_builder's
    // `register_lambda_expr` binds it to this Capture node, which has
    // no type slot, so a NESTED lambda's init-capture naming it
    // (`[a = e] { [b = a] … }`) inferred nothing and its field stayed
    // `auto`. Mirror the field's deduced type onto that declaration,
    // the way a structured binding's is (`synthesized_type`, read
    // first by `type_slot_of` and `outer_type_for_name`). sync_walk
    // visits an enclosing LambdaExpr before the ones in its body.
    //
    // #3088 r2 — the variable is a member of the closure object, read
    // in the body through the implicit object of `operator()`, which
    // is `const` unless the lambda is `mutable` ([expr.prim.lambda.
    // closure]/6): a by-copy init-capture is a `const` lvalue there, so
    // `[&b = a]` nested in it deduces `const int&` (`[b = a]` still
    // `int`: auto drops it). A by-reference one names its referent.
    if (Scope* inner = st.scope_for(&le);
        inner && !cap.children.empty() && cap.children[0]
        && cap.children[0]->kind == NodeKind::NameRef) {
        const Node& ft = *field.children[0];
        const Node* op = find_operator_def(classbody);
        const bool const_object = op
            && op->keyword_id == KeywordId::Const
            && ft.kind != NodeKind::ReferenceType;
        const bool typed = !spells_auto(ft) && !ft.is_dependent;
        auto it = inner->by_name.find(cap.children[0]->text);
        if (typed && it != inner->by_name.end()) {
            for (Declaration* d : it->second) {
                if (d && d->ast_node == &cap && !d->synthesized_type) {
                    d->synthesized_type = deep_copy(ft);
                    if (const_object && !(ft.kind == NodeKind::QualifiedType
                                          && ft.keyword_id == KeywordId::Const)) {
                        d->synthesized_type = const_qualified(std::move(d->synthesized_type));
                        d->synthesized_type->captured_const_added = true;
                    }
                }
            }
        }
    }
}

void sync_for_lambda(Node& le, Node& root, Scope* enclosing,
                       SymbolTable& st) {
    if (le.text.empty()) return;
    if (le.children.empty()
        || le.children[0]->kind != NodeKind::CaptureList) return;
    Node& caps = *le.children[0];

    Node* closure = find_closure_class(root, le.text);
    if (!closure || closure->children.size() < 2) return;
    Node& classbody = *closure->children[1];
    if (classbody.kind != NodeKind::ClassBody) return;

    // Pair each Capture with the matching closure-field VarDecl by
    // iteration order — same pairing `bind_capture_types` already
    // relies on.
    std::size_t field_idx = 0;
    for (auto& cap_ptr : caps.children) {
        if (!cap_ptr) continue;
        Node& cap = *cap_ptr;
        while (field_idx < classbody.children.size()
               && classbody.children[field_idx]->kind != NodeKind::VarDecl) {
            ++field_idx;
        }
        if (field_idx >= classbody.children.size()) break;
        Node& field = *classbody.children[field_idx];
        ++field_idx;
        // Init-capture only (`cap.children.size() >= 2` with the
        // second child being the init expression). The field has
        // shape `VarDecl(Type, Name, Init)` — `children[2]` is its
        // own deep-copy of the init we need to sync from `cap`.
        if (cap.children.size() < 2) continue;
        if (field.children.size() < 3) continue;
        if (!cap.children[1] || !field.children[2]) continue;
        sync_resolved_decls(*cap.children[1], *field.children[2]);

        type_init_capture(le, cap, field, classbody, root, enclosing, st);
    }
}

void sync_walk(Node& n, Node& root, Scope* current, SymbolTable& st) {
    if (n.kind == NodeKind::LambdaExpr) {
        sync_for_lambda(n, root, current, st);
    }
    Scope* child = current;
    if (Scope* s = st.scope_for(&n)) child = s;
    for (auto& c : n.children) {
        if (c) sync_walk(*c, root, child, st);
    }
}

}  // namespace

void sync_closure_init_resolutions(SymbolTable& st, Node& root) {
    const ClosureClassIndex index(root);
    sync_walk(root, root, &st.root(), st);
}

namespace {

// True when `t` IS a placeholder anchor: `BuiltinType auto` for an
// `auto` local, `DecltypeExpr(auto)` for a `decltype(auto)` one. Both
// are spellings the outer declaration wore before deduction, neither
// is a type, and `bind_capture_types` copies whichever one it found
// into the closure field (#1283 C2 gap 4g added the second).
bool is_capture_placeholder(const Node& t) {
    // The name of a class template without arguments, which class template
    // argument deduction replaces (`apply_ctad`, after the copy was taken).
    if ((t.kind == NodeKind::NameRef || t.kind == NodeKind::QualifiedName)
        && t.resolved_decl && t.resolved_decl->kind == DeclKind::Type
        && t.resolved_decl->template_decl_node)
        return true;
    return is_auto_builtin(t) || ast_helpers::is_decltype_auto(t);
}

// Does `t` still carry a placeholder anchor anywhere down its
// single-child wrapper chain? `const auto&` reaches the field as
// `ReferenceType(QualifiedType const (auto))`, so the anchor is TWO
// levels down and a test that only looks at the top two nodes reads
// the field as "already bound" (#1283 C2 gap 4g).
bool type_carries_placeholder(const Node& t) {
    if (is_capture_placeholder(t)) return true;
    if (t.children.size() != 1 || !t.children[0]) return false;
    return type_carries_placeholder(*t.children[0]);
}

// Splice the DEDUCED outer type into the field's placeholder anchor by
// walking the two types in PARALLEL. The field's type slot is a COPY
// of the outer declaration's type node (that is how `bind_capture_types`
// built it) and `resolve_auto` splices its deduction into the same
// position of the original, so the two chains have the same shape and
// the outer node facing the anchor is exactly what the anchor must
// become — `const auto&` / `auto*` / `decltype(auto)` all fall out of
// the same walk instead of one hand-written shape each. Refuses when
// the outer side is still a placeholder (swapping one anchor for
// another would report progress forever — #577's non-convergence) and
// when the shapes disagree.
bool splice_placeholder_parallel(NodePtr& field_slot, const Node& outer) {
    if (!field_slot) return false;
    if (is_capture_placeholder(*field_slot)) {
        if (is_capture_placeholder(outer)) return false;
        field_slot = deep_copy(outer);
        return true;
    }
    if (field_slot->kind != outer.kind) return false;
    if (field_slot->children.size() != 1 || outer.children.size() != 1) return false;
    if (!outer.children[0]) return false;
    return splice_placeholder_parallel(field_slot->children[0], *outer.children[0]);
}

// Is the type in the field of a capture, or what it refers to, `decltype(e)` or an
// alias of a reference?
bool field_type_stands_for_another(const Node& t, const Scope* from, SymbolTable& st) {
    const Node& of = t.kind == NodeKind::ReferenceType && t.children.size() == 1 && t.children[0] ? *t.children[0] : t;
    return of.kind == NodeKind::DecltypeExpr || reference_named_by_alias(of, from, st);
}

// Is the innermost type of both chains one name, dependent in `outer`?
bool same_dependent_name(const Node& field, const Node& outer) {
    if (field.kind != outer.kind) return false;
    if (field.kind == NodeKind::NameRef) return outer.is_dependent && field.text == outer.text;
    return field.children.size() == 1 && outer.children.size() == 1 && field.children[0]
        && outer.children[0] && same_dependent_name(*field.children[0], *outer.children[0]);
}

// See declaration in bind_capture_types.h. Returns the number of
// fields it newly bound.
int resolve_captures_for_lambda(Node& le, Node& root, Scope* enclosing,
                                SymbolTable& st, bool in_instance) {
    if (le.text.empty()) return 0;
    if (le.children.empty()
        || le.children[0]->kind != NodeKind::CaptureList) return 0;
    Node& caps = *le.children[0];

    Node* closure = find_closure_class(root, le.text);
    if (!closure || closure->children.size() < 2) return 0;
    Node& classbody = *closure->children[1];
    if (classbody.kind != NodeKind::ClassBody) return 0;

    int bound_count = 0;

    // Same order-based Capture/field pairing the two passes above use.
    std::size_t field_idx = 0;
    for (auto& cap_ptr : caps.children) {
        if (!cap_ptr) continue;
        Node& cap = *cap_ptr;
        while (field_idx < classbody.children.size()
               && classbody.children[field_idx]->kind != NodeKind::VarDecl) {
            ++field_idx;
        }
        // A pack without elements has no field.
        if (in_instance && cap.punct_id == PunctuatorId::Ellipsis) continue;
        if (field_idx >= classbody.children.size()) break;
        Node& field = *classbody.children[field_idx];
        ++field_idx;
        // An init-capture that `sync_closure_init_resolutions` left `auto`: that pass
        // walks no instance and runs once, and `[c = c]` in `for (auto [n, c] : {P{1}, P{2}})`
        // has a type only when `begin()` of the list is resolved.
        if (cap.children.size() >= 2) {
            if (!cap.children[1] || field.children.empty()
                || !field.children[0] || !spells_auto(*field.children[0])) continue;
            type_init_capture(le, cap, field, classbody, root, enclosing, st);
            if (!spells_auto(*field.children[0])) ++bound_count;
            continue;
        }
        if (cap.children.empty() || !cap.children[0]) continue;
        const Node& cap_name = *cap.children[0];
        if (cap_name.kind != NodeKind::NameRef) continue;
        if (field.children.empty() || !field.children[0]) continue;
        // #3398 — `decltype(f(x)) r = y;`, `std::vector<int>::reference r = v[0];`:
        // whether the entity is a reference is known now that names and calls are
        // resolved.
        const bool by_copy = !cap.is_pack;
        const Node& held = *field.children[0];
        const bool resolved_reference = by_copy && held.kind == NodeKind::ReferenceType     // `Id<int&>::type`
            && !held.children.empty() && held.children[0] && held.children[0]->kind != NodeKind::FunctionType;
        const bool stands_for = !type_carries_placeholder(*field.children[0])
            && (resolved_reference
                || field_type_stands_for_another(*field.children[0], enclosing, st));
        if (!stands_for && !type_carries_placeholder(*field.children[0])) {
            continue;  // already bound by `bind_capture_types`
        }
        const Declaration* outer_d = nullptr;
        const Node* outer_t =
            outer_type_for_name(cap_name.text, enclosing, st,
                                cap_name.tu_order, &outer_d);
        if (!outer_t) continue;
        NodePtr adjusted_param_t;
        outer_t = adjust_captured_param_type(outer_d, outer_t,
                                             adjusted_param_t, st,
                                             enclosing);
        // [expr.prim.lambda.capture]/10, same peel as
        // `bind_capture_types` (#395): a capture names the ENTITY, so
        // a captured reference contributes its REFERENT type.
        const NodePtr by_decltype = declared_by_decltype(*outer_t, outer_d, st, stands_for);
        if (by_decltype) outer_t = by_decltype.get();
        else if (stands_for && outer_t->kind != NodeKind::ReferenceType) continue;
        note_captured_as(field, *outer_t, outer_d);
        if (outer_t->kind == NodeKind::ReferenceType
            && !outer_t->children.empty() && outer_t->children[0]
            // The copy of a reference to a function refers to it, too.
            && (cap.is_pack || outer_t->children[0]->kind != NodeKind::FunctionType)) {
            outer_t = outer_t->children[0].get();
        }
        // `decltype((v))&& w = v;`: what it refers to is written as a reference, too.
        const NodePtr referent = stands_for && !by_decltype ? declared_by_decltype(*outer_t, outer_d, st, true) : nullptr;
        if (referent) outer_t = referent->kind == NodeKind::ReferenceType ? referent->children[0].get() : referent.get();
        else if (stands_for && !by_decltype && outer_t->kind == NodeKind::DecltypeExpr) continue;
        // Still undeduced upstream — leave the anchor alone rather
        // than swapping one placeholder for another.
        if (is_capture_placeholder(*outer_t)) continue;
        // #3031 — same as `bind_capture_types`: a constexpr entity is
        // const (`constexpr auto v = …;` reaches here once deduced).
        NodePtr constexpr_t;
        if (outer_d && outer_d->is_constexpr) {
            constexpr_t = deep_copy(*outer_t);
            qualify_constexpr_object(constexpr_t, *outer_d, st, enclosing,
                                     nullptr);
            outer_t = constexpr_t.get();
        }
        // Wave d13 residue — as in `bind_capture_types`: a capture of an
        // enclosing const lambda's by-copy capture.
        NodePtr const_copy_t;
        if (capture_names_const_copy(cap_name.text,
                                     field.children[0]->kind != NodeKind::ReferenceType,
                                     outer_d, enclosing, root)) {
            outer_t = const_qualified_copy(outer_t, const_copy_t);
            if (const_copy_t) field.captured_const_added = true;
        }
        // A by-REFERENCE capture wears a `ReferenceType` the peeled
        // outer type no longer has: that node is the CAPTURE's, not
        // the entity's, so step past it before the parallel walk.
        NodePtr* target = &field.children[0];
        if ((*target)->kind == NodeKind::ReferenceType && !(stands_for && by_copy)
            && outer_t->kind != NodeKind::ReferenceType
            && !(*target)->children.empty() && (*target)->children[0]) {
            target = &(*target)->children[0];
        }
        // A template parameter `T` whose copy the closure's scope resolved to a class
        // template `::T`: it is put back each time, and that is no progress.
        const bool parameter_again = same_dependent_name(**target, *outer_t);
        if (stands_for) *target = deep_copy(*outer_t);
        else if (!splice_placeholder_parallel(*target, *outer_t)) continue;
        // The copy has just left the scope it was written in — same
        // #917 pin `bind_capture_types` applies at its own splice.
        if (field.children[0]) {
            pin_local_type_names(*field.children[0], enclosing, st);
        }
        if (!parameter_again) ++bound_count;
    }
    return bound_count;
}

int resolve_captures_walk(Node& n, Node& root, Scope* current,
                          SymbolTable& st, bool in_instance) {
    int bound = 0;
    if (n.kind == NodeKind::LambdaExpr) {
        bound += resolve_captures_for_lambda(n, root, current, st, in_instance);
    }
    Scope* child = current;
    if (Scope* s = st.scope_for(&n)) child = s;
    for (auto& c : n.children) {
        if (c) bound += resolve_captures_walk(*c, root, child, st, in_instance);
    }
    return bound;
}

}  // namespace

int resolve_capture_auto_types(SymbolTable& st, Node& root) {
    const ClosureClassIndex index(root);
    int bound = resolve_captures_walk(root, root, &st.root(), st, false);
    const InstanceRegistry* registry = st.instance_registry();
    if (!registry || !st.has_untyped_instance_capture()) return bound;
    for (std::size_t i = 0; i < registry->entries().size(); ++i) {
        const auto& inst = registry->entries()[i];
        if (inst && !inst->pruned && inst->tree)
            bound += resolve_captures_walk(*inst->tree, *inst->tree, &st.root(), st, true);
    }
    return bound;
}
