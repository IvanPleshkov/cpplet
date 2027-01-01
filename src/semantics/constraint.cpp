#include "semantics/constraint.h"

#include "semantics/constraint_values.h"
#include "semantics/validate_const_correctness.h"

#include "parser/ast.h"
#include "semantics/builtin_kinds.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"
#include "semantics/adl.h"
#include "semantics/ast_helpers.h"
#include "semantics/ast_layout.h"
#include "semantics/specialize.h"
#include "semantics/using_declarations.h"
#include "semantics/value_category.h"
#include "semantics/validate_member_access.h"

#include "semantics/lookup.h"
#include "semantics/object_class.h"
#include "semantics/operand_validity.h"
#include "semantics/overload.h"
#include "semantics/overload_internal.h"

#include <cstring>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

// [expr.sizeof]/1, [expr.alignof]/1: `void` and a function type have no size, nor has a reference to one.
bool type_has_no_size(const Node& type, SymbolTable& st, const Scope* scope) {
    const Node* t = &type;
    for (int hops = 0; t && hops < 32; ++hops) {
        if ((t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ReferenceType) && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        const Node* next = peel_type_alias_chain(t, st, scope, st.instance_registry());
        if (!next || next == t) break;
        t = next;
    }
    return t && (t->kind == NodeKind::FunctionType
                 || (t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Void));
}

// Chase a class Declaration to one that carries a body scope — the ONE
// copy lives in semantics/ast_layout.cpp (#2300 T4: the AST layout
// description needs it too).
using semantics::canonical_class_decl;

// Resolve a type-shape node (the substituted receiver type after
// `peel_ref_cv` + the TemplateId / pointer peels) to its class
// Declaration. Walks every reachable shape:
//   - `NameRef`                              → resolved_decl or lookup
//   - `TemplateId(NameRef, …)`               → NameRef's resolved_decl
//   - `QualifiedName(NS, …, NameRef)`        → trailing leaf's pin
//   - `QualifiedName(NS, …, TemplateId(NR))` → leaf-Template's NR pin
// Without the last shape, fully-qualified `std::allocator<int>`
// receivers in a concept body slipped past the member-lookup gate
// because `QualifiedName.children.back()->resolved_decl` returns
// null for a trailing `TemplateId` (the resolver pins the inner
// `NameRef`, not the TemplateId wrapper).
// #681: `find_direct` sees only DIRECT members, but a class with base
// classes may inherit the probed name — "not found directly" is not
// "provably absent" there, and the one-sided oracle must pass, not
// reject. Shared by the four member-existence probes below.
}  // namespace  (#742: the two probes below are shared with overload_signature.cpp)
bool bases_may_hide_member(const Scope* member_scope) {
    return member_scope
        && member_scope->kind == ScopeKind::Class
        && member_scope->owning_decl
        && !member_scope->owning_decl->bases.empty();
}

const Declaration* resolve_class_decl_for_concept(const Node& base,
                                                    SymbolTable& st,
                                                    const Scope* eval_scope) {
    // `N::It` with `using N = Range<int>;` is the class of the instance, whatever the name was bound to.
    if (base.kind == NodeKind::QualifiedName) {
        const Declaration* const own = member_in_instance(base, st, eval_scope);
        if (own && own->kind == DeclKind::Type && own->introduced_scope && !own->is_template) return canonical_class_decl(own);
    }
    const Declaration* cls = base.resolved_decl;
    if (!cls && base.kind == NodeKind::TemplateId
        && !base.children.empty() && base.children[0]) {
        cls = base.children[0]->resolved_decl;
    }
    if (!cls && base.kind == NodeKind::QualifiedName
        && !base.children.empty() && base.children.back()) {
        const Node& leaf = *base.children.back();
        cls = leaf.resolved_decl;
        if (!cls && leaf.kind == NodeKind::TemplateId
            && !leaf.children.empty() && leaf.children[0]) {
            cls = leaf.children[0]->resolved_decl;
        }
    }
    if (!cls && eval_scope) {
        std::vector<std::string_view> path;
        auto add_leaf_name = [&](const Node& n) {
            if (n.kind == NodeKind::NameRef) {
                path.push_back(n.text);
            } else if (n.kind == NodeKind::TemplateId
                       && !n.children.empty()
                       && n.children[0]->kind == NodeKind::NameRef) {
                path.push_back(n.children[0]->text);
            }
        };
        if (base.kind == NodeKind::NameRef) {
            path.push_back(base.text);
        } else if (base.kind == NodeKind::TemplateId
                   && !base.children.empty()
                   && base.children[0]->kind == NodeKind::NameRef) {
            path.push_back(base.children[0]->text);
        } else if (base.kind == NodeKind::QualifiedName) {
            for (const auto& c : base.children) {
                if (c) add_leaf_name(*c);
            }
        }
        if (!path.empty()) {
            LookupRequest req;
            req.path = std::move(path);
            req.from_scope = const_cast<Scope*>(eval_scope);
            req.kind = LookupKind::Ordinary;
            LookupResult res = lookup(st, req);
            if (res.found_any() && !res.is_ambiguous
                && res.candidates.size() == 1) {
                cls = res.candidates.front();
            } else if (res.found_any()) {
                // Multiple candidates (forward decl + definition);
                // canonical_class_decl will pick the one with a body.
                for (const Declaration* d : res.candidates) {
                    if (d->kind == DeclKind::Type) { cls = d; break; }
                }
            }
        }
    }
    return canonical_class_decl(cls);
}
namespace {

// Structural equality on AST subtrees. Compares the kind plus all
// payload fields that matter for atomic constraints (text for
// NameRefs, keyword / punct identifiers, integer values), then
// recurses on children. Source-location and `is_dependent` flags
// are ignored — two atoms that differ only by where they were
// written or whether the original carried `T` vs `int` (after
// substitution) compare equal.
bool nodes_equivalent(const Node& a, const Node& b) {
    if (a.kind != b.kind) return false;
    if (a.text != b.text) return false;
    if (a.keyword_id != b.keyword_id) return false;
    if (a.punct_id != b.punct_id) return false;
    if (a.int_value != b.int_value) return false;
    if (a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        if (!nodes_equivalent(*a.children[i], *b.children[i])) return false;
    }
    return true;
}

// One atomic constraint. `tree` is the substituted expression;
// `source` is its provenance, the address of the atom's expression
// node; null where the atom is not one expression of the program (a
// concept-id whose concept is not known, a fold expression).
//
// Provenance is what makes concept-id inlining safe (#367). Naïve
// inlining would collapse two distinct concepts with textually equal
// bodies (`concept A = true;` / `concept B = true;`) into the same
// atom, so `A<T> && B<T>` would stop being more constrained than
// `A<T>`. Keying an inlined atom on its defining node keeps those
// apart while still letting two references to the SAME concept —
// `Integral<T>` directly, and `Integral<T>` reached through
// `SignedIntegral<T>`'s body — compare equal, which is exactly the
// subsumption the standard asks for.
//
// An atom written in two requires-clauses is two expressions
// ([temp.constr.atomic]/2): `requires (sizeof(T) > 2)` and `requires
// (sizeof(T) > 2) && D<T>` are not ordered.
//
// The clauses that `&&` and `||` make of an atom share its tree: nobody writes to it.
struct Atom {
    const Node* source = nullptr;
    std::shared_ptr<const Node> tree;
};

bool atoms_equivalent(const Atom& a, const Atom& b) {
    if (a.source != b.source) return false;
    if (a.tree == b.tree) return true;
    return a.tree && b.tree && nodes_equivalent(*a.tree, *b.tree);
}

// Normal-form representation. For DNF, the outer vector is a
// disjunction and each inner Clause is a conjunction of atoms. For
// CNF the roles flip: outer = conjunction, inner = disjunction. Both
// share the same in-memory shape; only the interpretation differs at
// the subsumes() call site.
using Clause = std::vector<Atom>;
struct NormalForm {
    std::vector<Clause> clauses;
};

// How deep concepts may name each other. The operands of `&&` and `||` do not count: with them
// `std::contiguous_iterator` went over the limit, its innermost concepts became atoms of their
// own, and it did not subsume `std::random_access_iterator`. No concept can name itself
// ([temp.concept]/5), so the limit is only for a tree that should have been refused.
constexpr int kSubsumptionDepthLimit = 64;

const Declaration* lookup_concept(const Node& name, const Scope* scope) {
    // Fast path — the IR lowerer (and the resolver, when it can) pins
    // the concept's Declaration on the head node. Trust that pin
    // before walking scopes; it also handles `QualifiedName` heads
    // (`std::derived_from`) which the textual scope walk below
    // doesn't cover.
    if (name.resolved_decl
        && name.resolved_decl->kind == DeclKind::Concept) {
        return name.resolved_decl;
    }
    // QualifiedName head (`A::B::concept_name`) — the leaf NameRef
    // carries the pinned Declaration. Mirrors the fallback the
    // IR lowerer relies on.
    if (name.kind == NodeKind::QualifiedName
        && !name.children.empty()
        && name.children.back()
        && name.children.back()->resolved_decl
        && name.children.back()->resolved_decl->kind == DeclKind::Concept) {
        return name.children.back()->resolved_decl;
    }
    if (name.kind != NodeKind::NameRef) return nullptr;
    const std::string_view nm = name.text;
    for (const Scope* s = scope; s; s = s->parent) {
        const auto* hit = s->find_direct(nm);
        if (!hit) continue;
        for (const Declaration* d : *hit) {
            if (d->kind == DeclKind::Concept) return d;
        }
    }
    return nullptr;
}

// The member template `Out<T>::template M`, the head of a template-id,
// names through a class template (#3262); null for any other name.
const Declaration* member_template_of_path(const Node& head) {
    if (head.kind != NodeKind::QualifiedName || head.children.size() != 2
        || !head.children[0] || !head.children[1]
        || head.children[0]->kind != NodeKind::TemplateId
        || head.children[1]->kind != NodeKind::NameRef
        || head.children[0]->children.empty() || !head.children[0]->children[0]) {
        return nullptr;
    }
    const Node& q = *head.children[0]->children[0];
    const Declaration* cls = q.resolved_decl;
    if (!cls && q.kind == NodeKind::QualifiedName && !q.children.empty()
        && q.children.back()) {
        cls = q.children.back()->resolved_decl;
    }
    const Scope* body =
        cls && cls->template_decl_node ? class_scope_of(*cls) : nullptr;
    const auto* hit =
        body ? body->find_direct(head.children[1]->text) : nullptr;
    return hit && hit->size() == 1 && hit->front()->is_template
        ? hit->front() : nullptr;
}

// The member templates in `n` whose specialisations wait for the enclosing
// class: the pattern's fold left them to the substituted atom.
void collect_waiting_member_templates(const Node& n, SymbolTable& st,
                                      std::vector<const Node*>& out) {
    if (n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        const Declaration* member = member_template_of_path(*n.children[0]);
        if (member && member->template_decl_node
            && specializations_name_enclosing(*member, st)) {
            out.push_back(member->template_decl_node);
        }
    }
    for (const auto& c : n.children) {
        if (c) collect_waiting_member_templates(*c, st, out);
    }
}

// Is there an object `C<…>()` or `C<…>{}` of a class template in `n`? Converted to an
// arithmetic type it may be a constant (`fold_variable_templates`).
bool holds_object_of_class_template(const Node& n) {
    if (n.kind == NodeKind::CallExpr && n.children.size() == 2 && n.children[0] && n.children[1]
        && (n.children[1]->kind == NodeKind::ArgList || n.children[1]->kind == NodeKind::InitList)
        && n.children[1]->children.empty()) {
        const Node* const callee = n.children[0].get();
        const Node* const last = callee->kind == NodeKind::QualifiedName && !callee->children.empty()
            ? callee->children.back().get() : callee;
        const Declaration* const d = last ? last->resolved_decl : nullptr;
        if (last && (last->kind == NodeKind::TemplateId
                     || (d && d->ast_node && (d->ast_node->kind == NodeKind::UsingAliasDecl
                                              || d->ast_node->kind == NodeKind::TypedefDecl)))) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && holds_object_of_class_template(*c); });
}

// The live `TemplateDecl` node a constraint atom's TemplateId head
// names — the declaration `fold_variable_templates_in` folds
// through. The resolver pins the head (`NameRef`, or the
// `QualifiedName` wrapper / its leaf for `n::v<A>`); a scope walk by
// leaf name covers heads it never pinned. Returns null when the name
// isn't a template, which leaves the caller's fold a no-op.
const Node* template_decl_for_head(const Node& tid, const Scope* scope) {
    if (tid.children.empty() || !tid.children[0]) return nullptr;
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    if (!d) {
        const Node* leaf = &head;
        if (leaf->kind == NodeKind::QualifiedName
            && !leaf->children.empty() && leaf->children.back()) {
            leaf = leaf->children.back().get();
        }
        if (leaf->kind != NodeKind::NameRef) return nullptr;
        if (const Declaration* member = member_template_of_path(head)) {
            return member->template_decl_node;
        }
        for (const Scope* s = scope; s && !d; s = s->parent) {
            const auto* hit = s->find_direct(leaf->text);
            if (!hit) continue;
            for (const Declaration* cand : *hit) {
                if (cand->is_template && cand->template_decl_node) {
                    d = cand;
                    break;
                }
            }
        }
    }
    return d ? d->template_decl_node.get() : nullptr;
}

}  // namespace

// [dcl.fct]/5 — a parameter whose type is an array or a function type after the substitution is a
// pointer: `T x` with `T = int[3]` declares `int* x` (`const T x`: `const int* x`, the cv of an
// array type being its elements', [basic.type.qualifier]/3), and with `T = void()` declares
// `void (*x)()`. Declared in deduce.h.
void adjust_parameter_type(NodePtr& type, SymbolTable& st, const Scope* scope) {
    std::vector<const Node*> cv;   // outermost first
    const Node* core = type.get();
    for (int hop = 0; hop < 16; ++hop) {
        for (; core->kind == NodeKind::QualifiedType && core->children.size() == 1 && core->children[0];
             core = core->children[0].get()) cv.push_back(core);
        if (core->kind != NodeKind::NameRef && core->kind != NodeKind::QualifiedName
            && core->kind != NodeKind::TemplateId) break;
        const Node* const named = peel_type_alias_chain(core, st, scope, st.instance_registry());
        if (!named || named == core) return;
        core = named;
    }
    const bool array = core->kind == NodeKind::ArrayType && !core->children.empty() && core->children[0];
    if (!array && core->kind != NodeKind::FunctionType) return;
    const auto wrap = [&](NodeKind kind, KeywordId keyword, NodePtr inner) {
        auto out = std::make_unique<Node>();
        out->kind = kind;
        out->keyword_id = keyword;
        out->start_loc = type->start_loc;
        out->end_loc = type->end_loc;
        out->children.push_back(std::move(inner));
        return out;
    };
    NodePtr pointee = deep_copy(array ? *core->children[0] : *core);
    for (auto it = cv.rbegin(); array && it != cv.rend(); ++it)   // cv on a function type: none
        pointee = wrap(NodeKind::QualifiedType, (*it)->keyword_id, std::move(pointee));
    type = wrap(NodeKind::PointerType, KeywordId::Invalid, std::move(pointee));
}

namespace {

// `mapping` / `packs` are the arguments the constraint is checked with.
// A `decltype(x)` whose `x` is a PARAMETER declared with a dependent
// type (`template<class T> int f(T x) requires Int<decltype(x)>`)
// denotes that parameter's declared type ([dcl.type.decltype]/1.3) with
// those arguments for the template's parameters ([temp.constr.constr]/1:
// constraints are checked after substitution). The reducer answers from
// the pin — the pattern's parameter, still declared `T` — and refuses,
// so the concept read `Int<T>`'s fail-open verdict and `f(L{})` took
// the constrained overload.
NodePtr param_decltype_through_mapping(const Node& dt,
                                       const SubstitutionMap& mapping,
                                       const SubstitutionPackMap& packs,
                                       SymbolTable& st) {
    if (mapping.empty() || dt.children.size() != 1 || !dt.children[0]) {
        return nullptr;
    }
    const Node& op = *dt.children[0];   // `decltype((x))` is not this
    if (op.kind != NodeKind::NameRef || !op.resolved_decl
        || !op.resolved_decl->ast_node) {
        return nullptr;
    }
    const Node& pd = *op.resolved_decl->ast_node;
    // Type and name only: no pack, no array / function declarator whose
    // parameter adjustment ([dcl.fct]/5) the slot does not spell.
    if (pd.kind != NodeKind::ParamDecl || pd.is_pack
        || pd.children.size() != 2 || !pd.children[0]
        || !tree_has_dependent_name_ref(*pd.children[0])) {
        return nullptr;
    }
    SubstitutionResult sub =
        substitute(*pd.children[0], mapping, packs, st.target_info());
    if (!sub.ok || !sub.tree || tree_has_dependent_name_ref(*sub.tree)) {
        return nullptr;
    }
    reduce_alias_types_deep(sub.tree, st);
    adjust_parameter_type(sub.tree, st, nullptr);
    return std::move(sub.tree);
}

// Before the arguments are substituted (substitution does not carry the
// pin of a name declared inside a template across the boundary, so the
// parameter is only reachable here): each such `decltype` in a copy of
// `args` is replaced by its substituted declared type. True when one was.
bool has_decltype(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    for (const auto& c : n.children) {
        if (c && has_decltype(*c)) return true;
    }
    return false;
}
bool replace_param_decltypes(NodePtr& n, const SubstitutionMap& mapping,
                             const SubstitutionPackMap& packs, SymbolTable& st) {
    if (!n) return false;
    if (n->kind == NodeKind::DecltypeExpr) {
        NodePtr t = param_decltype_through_mapping(*n, mapping, packs, st);
        // `decltype(x + 1L)`: the operand over parameters of the substituted types.
        if (!t && !mapping.empty()) {
            const Scope* const params = parameter_scope_of_atom(*n, mapping, packs, st, nullptr);
            SubstitutionResult sub = params ? substitute(*n, mapping, packs, st.target_info())
                                            : SubstitutionResult{};
            if (sub.ok && sub.tree) {
                pin_parameters(*sub.tree, *params);
                t = std::move(sub.tree);
            }
        }
        if (!t) return false;
        t->start_loc = n->start_loc;
        t->end_loc = n->end_loc;
        n = std::move(t);
        return true;
    }
    bool any = false;
    for (auto& c : n->children) {
        if (replace_param_decltypes(c, mapping, packs, st)) any = true;
    }
    return any;
}

// A `decltype(e)` inside a substituted concept argument denotes a TYPE
// ([dcl.type.decltype]): `Addable<decltype(x)>` for `L x` is
// `Addable<L>`. Left as written, it reaches the requires-expression's
// parameters as their declared type (`requires(T a, T b)` binds `a` to
// `decltype(x)`), a shape the requirement walker cannot see through, so
// every operand check took its permissive exit and the concept read
// satisfied for any `L`. Each DecltypeExpr is replaced by the type
// `infer_decltype_type` answers through the key hook's reducer
// (`reduce_decltype_template_arg`, the one authority, with its
// dependent / unspellable refusals); anything it cannot answer is left
// byte-identical.
//
// `this_scope` (null for most callers) types an operand that reads
// `this` (`decltype(this->m)`): scope-less, `this` has no type at all,
// so the operand stayed as written and the concept read satisfied for
// `C<L>`. It is only ever the scope the concept-id was WRITTEN in (see
// `this_typing_scope`), so the `this` it types is the operand's own.
void reduce_decltype_types_deep(NodePtr& n, SymbolTable& st,
                                const Scope* this_scope = nullptr) {
    if (!n) return;
    if (n->kind == NodeKind::DecltypeExpr) {
        NodePtr denoted = reduce_decltype_template_arg(*n, st);
        if (!denoted && this_scope) {
            denoted = reduce_decltype_template_arg(*n, st, this_scope);
        }
        if (denoted) {
            denoted->start_loc = n->start_loc;
            denoted->end_loc = n->end_loc;
            n = std::move(denoted);
        }
        return;
    }
    for (auto& c : n->children) reduce_decltype_types_deep(c, st, this_scope);
}

// [expr.prim.this]/2: `this` in a member function's body is a prvalue
// whose type is the member's class — a question of WHERE it was
// written. The evaluator's scope answers it only when the concept-id's
// arguments lie in the body of that scope's own function, outside any
// template (an instance body or a non-template member): the lowerer's
// scope over `C<L>::k`, never a call site that evaluates a trailing
// requires-clause from another class's member, and never a pattern,
// where `this` is the current instantiation. A lambda's `this` (a
// ThisExpr reading its capture) is typed through its pins already.
bool has_plain_this(const Node& n) {
    if (n.kind == NodeKind::ThisExpr) return n.children.empty();
    for (const auto& c : n.children) {
        if (c && has_plain_this(*c)) return true;
    }
    return false;
}
bool subtree_contains(const Node& root, const Node* target) {
    if (&root == target) return true;
    for (const auto& c : root.children) {
        if (c && subtree_contains(*c, target)) return true;
    }
    return false;
}
const Scope* this_typing_scope(const Node& args, const Scope* scope) {
    if (!scope || scope_inside_template(scope) || !has_plain_this(args)) {
        return nullptr;
    }
    for (const Scope* s = scope; s; s = s->parent) {
        if (s->kind == ScopeKind::Class) return nullptr;
        if (s->kind != ScopeKind::Function) continue;
        return s->ast_node && subtree_contains(*s->ast_node, &args)
            ? scope : nullptr;
    }
    return nullptr;
}

// Substitute `args` against the outer mapping and build a fresh inner
// mapping keyed by the concept's parameter names. The owned,
// substituted arg tree is appended to `storage` so the inner mapping's
// borrowed pointers stay valid for the caller's lifetime.
//
// A pack parameter (`template<class T, class... A> concept c = …`)
// binds into `inner_packs_out`, NOT `inner_out` (#719). Pairing the
// pack name with a single arg in the value map leaves every `A...` in
// the body an unexpanded `PackExpansion`, and the two evaluator
// branches then answer wrong in OPPOSITE directions: a trait CallExpr
// body reads the leftover expansion as a bogus extra argument and
// folds a wrong `false`, while a variable-template body
// (`is_constructible_v<T, Args...>`) fails to fold at all and falls
// through to `evaluate_constraint`'s fail-open "satisfied" default.
// Head/pack/tail positions follow the layout `build_mapping`
// (instantiate_keys.cpp) already uses for class templates. Binding an
// EMPTY pack is meaningful too — that is what expands `A...` to zero
// arguments for `constructible_from<T>`.
//
// The whole TemplateArgList is substituted in ONE call rather than
// arg-by-arg, because only the list-level walk expands a
// `PackExpansion` argument — the shape a `C<T, A...>` reference
// written inside another variadic template presents — into N
// arguments before the parameters are matched against them.
ConstraintResult eval_requires_expr(const Node& re, const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st, const Scope* scope);

bool has_requires_expression(const Node& n) {
    return n.kind == NodeKind::RequiresExpr
        || std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && has_requires_expression(*c); });
}

// `Is<!requires { V::b; }>`: a requires-expression in an argument is a value,
// and what it asks fails there, not the substitution.
bool replace_requires_expressions(NodePtr& n, const SubstitutionMap& mapping,
                                  const SubstitutionPackMap& packs,
                                  SymbolTable& st, const Scope* scope) {
    if (!n) return false;
    if (n->kind == NodeKind::RequiresExpr) {
        const ConstraintResult r = eval_requires_expr(*n, mapping, packs, st, scope);
        if (r.undecided) return false;
        auto lit = std::make_unique<Node>();
        lit->kind = NodeKind::BoolLit;
        lit->keyword_id = r.satisfied ? KeywordId::True : KeywordId::False;
        lit->start_loc = n->start_loc;
        lit->end_loc = n->end_loc;
        lit->tu_index = n->tu_index;
        n = std::move(lit);
        return true;
    }
    bool changed = false;
    for (auto& c : n->children) changed |= replace_requires_expressions(c, mapping, packs, st, scope);
    return changed;
}

// Where the concept being evaluated is named: in the declaration whose
// constraints or signature are asked for, else in the expression at `scope`.
const Scope* concept_use_scope(const Scope* scope, const Scope* definition) {
    const Scope* const use = current_substitution_scope() ? current_substitution_scope() : scope;
    return use && !scope_of_a_concept(use) ? use : definition;
}

bool holds_substituted_name(const Node& n);

// Does the substituted type `n` name a member of a template argument that is private or protected for `from`?
bool names_inaccessible_member(const Node& n, SymbolTable& st, const Scope* scope, const Scope* from, int depth = 0) {
    if (!from || n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::LambdaExpr) return false;
    if (n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children[0] && holds_substituted_name(*n.children[0])
        && !tree_has_dependent_name_ref(n)
        && qualified_name_provably_inaccessible(n, st, scope, from)) return true;
    if (std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
            return c && names_inaccessible_member(*c, st, scope, from, depth); })) return true;
    // `type_of<T>` with `using type_of = typename U::type`.
    const Declaration* const alias = depth < 8 && !tree_has_dependent_name_ref(n) && holds_substituted_name(n)
        ? alias_template_head_decl(n) : nullptr;
    const NodePtr target = alias ? expand_alias_template_pattern(n, *alias) : nullptr;
    return target && names_inaccessible_member(*target, st, scope, from, depth + 1);
}

bool build_concept_arg_mapping(const Declaration& concept_d,
                                 const Node& args,
                                 const SubstitutionMap& outer_mapping,
                                 const SubstitutionPackMap& outer_packs,
                                 std::vector<NodePtr>& storage,
                                 SubstitutionMap& inner_out,
                                 SubstitutionPackMap& inner_packs_out,
                                 SymbolTable& st,
                                 const Scope* scope,
                                 bool* waits = nullptr,
                                 bool* guessed = nullptr) {
    if (args.kind != NodeKind::TemplateArgList) return false;
    if (!concept_d.template_decl_node) return false;
    const Node& td = *concept_d.template_decl_node;
    if (td.children.empty()) return false;
    const Node& params = *td.children[0];
    if (params.kind != NodeKind::TemplateParamList) return false;

    const Node* args_in = &args;
    NodePtr args_pre;
    if (!outer_mapping.empty() && has_decltype(args)) {
        args_pre = deep_copy(args);
        if (replace_param_decltypes(args_pre, outer_mapping, outer_packs, st)) {
            args_in = args_pre.get();
        }
    }
    if (!outer_mapping.empty() && has_requires_expression(args)) {
        NodePtr folded = deep_copy(*args_in);
        if (replace_requires_expressions(folded, outer_mapping, outer_packs, st, scope)) {
            args_pre = std::move(folded);
            args_in = args_pre.get();
        }
    }
    // Outside every template there is nothing to substitute, and `decltype(f(2))` keeps the
    // functions that its names were resolved to.
    SubstitutionResult sub;
    if (outer_mapping.empty() && outer_packs.empty() && !tree_has_dependent_name_ref(*args_in)) {
        sub.ok = true;
        sub.tree = deep_copy(*args_in);
    } else {
        sub = substitute(*args_in, outer_mapping, outer_packs, st.target_info());
    }
    if (!sub.ok || !sub.tree) return false;
    const long waited_before = class_requests_waited_for(), guesses = undecided_alias_pick_count();
    // `typename T::type` that is private for the one who names the concept is no type: it stays as it is written, and
    // `names_missing_argument` finds it in the atoms that use the parameter.
    std::vector<NodePtr> inaccessible;
    for (const NodePtr& a : sub.tree->children)
        inaccessible.push_back(a && names_inaccessible_member(*a, st, scope, concept_use_scope(scope, nullptr)) ? deep_copy(*a) : nullptr);
    // Nested alias spellings survive substitution verbatim
    // (`const remove_reference_t<int&>&`); reduce them so the
    // concept body's atoms see the underlying types (#494).
    reduce_alias_types_deep(sub.tree, st);
    if (guessed) *guessed = undecided_alias_pick_count() != guesses;
    // `Same<decltype(t.f()), int>` where no `f` can be called is not satisfied: the operand is
    // judged before its type, which is read from the declaration of `f`, stands for it.
    if (std::any_of(sub.tree->children.begin(), sub.tree->children.end(), [&](const NodePtr& a) {
            return a && has_decltype(*a) && !tree_has_dependent_name_ref(*a)
                && type_provably_ill_formed(*a, st, scope); })) return false;
    reduce_decltype_types_deep(sub.tree, st, this_typing_scope(args, scope));
    if (waits && class_requests_waited_for() != waited_before && has_decltype(*sub.tree)
        && !tree_has_dependent_name_ref(*sub.tree)) return *waits = true, false;
    for (std::size_t i = 0; i < inaccessible.size() && i < sub.tree->children.size(); ++i)
        if (inaccessible[i]) sub.tree->children[i] = std::move(inaccessible[i]);
    storage.push_back(std::move(sub.tree));
    const Node& sargs = *storage.back();

    const auto param_name = [](const Node* p) {
        return p ? ast_helpers::template_param_name(*p) : std::string_view{}; };
    auto bind_value = [&](std::size_t param_i, std::size_t arg_i) {
        std::string_view pn = param_name(params.children[param_i].get());
        if (pn.empty() || !sargs.children[arg_i]) return;
        inner_out[pn] = sargs.children[arg_i].get();
    };

    // At most one pack, at any position (head, middle, tail).
    std::size_t pack_idx = SIZE_MAX;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        if (params.children[i] && params.children[i]->is_pack) {
            if (pack_idx != SIZE_MAX) return false;
            pack_idx = i;
        }
    }
    if (pack_idx == SIZE_MAX) {
        const std::size_t n = std::min(params.children.size(),
                                        sargs.children.size());
        for (std::size_t i = 0; i < n; ++i) bind_value(i, i);
        // H2 (#1623) — [temp.arg]/9: a parameter the concept-id leaves
        // out takes its DEFAULT (`template<class T, class U = long>
        // concept Small`, `Small<Big>`), substituted with the arguments
        // bound so far (a default may name an earlier parameter). Left
        // unbound, the body's `sizeof(U)` stayed dependent and the atom
        // read undecided-satisfied.
        for (std::size_t i = n; i < params.children.size(); ++i) {
            const Node* p = params.children[i].get();
            const std::string_view pn = param_name(p);
            const Node* defv = p ? ast_helpers::template_param_default(*p)
                                 : nullptr;
            if (pn.empty() || !defv) break;
            SubstitutionResult sd = substitute(*defv, inner_out, st.target_info());
            if (!sd.ok || !sd.tree) break;
            storage.push_back(std::move(sd.tree));
            inner_out[pn] = storage.back().get();
        }
        return true;
    }
    const std::size_t head_count = pack_idx;
    const std::size_t tail_count = params.children.size() - pack_idx - 1;
    if (sargs.children.size() < head_count + tail_count) return false;
    for (std::size_t i = 0; i < head_count; ++i) bind_value(i, i);
    const std::size_t pack_end = sargs.children.size() - tail_count;
    for (std::size_t k = 0; k < tail_count; ++k) {
        bind_value(pack_idx + 1 + k, pack_end + k);
    }
    std::string_view pack_name = param_name(params.children[pack_idx].get());
    if (!pack_name.empty()) {
        auto& pack_list = inner_packs_out[pack_name];
        for (std::size_t i = head_count; i < pack_end; ++i) {
            if (sargs.children[i]) pack_list.push_back(sargs.children[i].get());
        }
    }
    return true;
}

enum class NF { DNF, CNF };

// `in_concept` is true while normalising the body of an inlined
// concept.
NormalForm normalize(const Node& expr,
                      const SubstitutionMap& mapping,
                      const SubstitutionPackMap& packs,
                      SymbolTable& st, const Scope* scope,
                      NF mode, int depth, bool in_concept);

// `lhs op rhs` where `op` follows DNF/CNF distribution depending on
// whether op-kind matches the surrounding mode. For DNF: `||`
// concatenates clause lists, `&&` distributes (Cartesian product of
// conjunctive clauses). For CNF the roles swap.
NormalForm combine(NormalForm lhs, NormalForm rhs, bool distribute) {
    if (!distribute) {
        // Concatenate.
        for (Clause& c : rhs.clauses) lhs.clauses.push_back(std::move(c));
        return lhs;
    }
    // Distribute: produce one merged clause for each (l, r) pair.
    NormalForm out;
    for (const Clause& cl : lhs.clauses) {
        for (const Clause& cr : rhs.clauses) {
            Clause merged;
            merged.reserve(cl.size() + cr.size());
            for (const Atom& a : cl) merged.push_back(a);
            for (const Atom& a : cr) merged.push_back(a);
            out.clauses.push_back(std::move(merged));
        }
    }
    return out;
}

NormalForm atomic_form(const Node& expr, NodePtr tree, bool in_concept) {
    Atom a;
    a.source = in_concept || (expr.kind != NodeKind::TemplateId && expr.kind != NodeKind::FoldExpr) ? &expr : nullptr;
    a.tree = std::move(tree);
    NormalForm out;
    Clause c;
    c.push_back(std::move(a));
    out.clauses.push_back(std::move(c));
    return out;
}

NormalForm normalize(const Node& expr,
                      const SubstitutionMap& mapping,
                      const SubstitutionPackMap& packs,
                      SymbolTable& st, const Scope* scope,
                      NF mode, int depth, bool in_concept) {
    if (depth > kSubsumptionDepthLimit) {
        // Give up — treat as opaque atom to avoid runaway expansion
        // on pathological / recursive concept references.
        SubstitutionResult sub = substitute(expr, mapping, packs, st.target_info());
        NodePtr atom = (sub.ok && sub.tree) ? std::move(sub.tree)
                                              : deep_copy(expr);
        return atomic_form(expr, std::move(atom), in_concept);
    }
    if (expr.kind == NodeKind::ParenExpr && expr.children.size() == 1) {
        return normalize(*expr.children[0], mapping, packs, st, scope,
                          mode, depth, in_concept);
    }
    if (expr.kind == NodeKind::BinaryOp && expr.children.size() == 2
        && (expr.punct_id == PunctuatorId::LogicalAnd
             || expr.punct_id == PunctuatorId::LogicalOr)) {
        NormalForm l = normalize(*expr.children[0], mapping, packs,
                                   st, scope, mode, depth, in_concept);
        NormalForm r = normalize(*expr.children[1], mapping, packs,
                                   st, scope, mode, depth, in_concept);
        const bool is_and = (expr.punct_id == PunctuatorId::LogicalAnd);
        // In DNF, `&&` distributes and `||` concatenates.
        // In CNF the roles swap.
        const bool distribute = (mode == NF::DNF) ? is_and : !is_and;
        return combine(std::move(l), std::move(r), distribute);
    }
    // Concept-id (`C<args>`, including the `C<T>` atom scope_builder
    // synthesises for a type-constrained param `template<C T>`):
    // inline the concept's body under a mapping from its parameters
    // to `args`, so `SignedIntegral<T>` normalises to the same atom
    // set as `Integral<T> && __is_signed(T)` and subsumption can see
    // the strict superset (#367). Each atom below here is keyed on
    // its defining node, which is what keeps two same-bodied concepts
    // discriminable — see `Atom`.
    if (expr.kind == NodeKind::TemplateId && expr.children.size() >= 2
        && expr.children[0] && expr.children[1]) {
        if (const Declaration* cd = lookup_concept(*expr.children[0], scope)) {
            if (const Node* body = cd->associated_constraints().head) {
                SubstitutionMap inner;
                SubstitutionPackMap inner_packs;
                std::vector<NodePtr> storage;  // keeps `inner` alive
                if (build_concept_arg_mapping(*cd, *expr.children[1],
                                                mapping, packs,
                                                storage, inner, inner_packs,
                                                st, scope)) {
                    return normalize(*body, inner, inner_packs,
                                      st, scope, mode, depth + 1,
                                      /*in_concept=*/true);
                }
            }
        }
    }
    // Atomic: substitute (or copy verbatim on failure) and emit a
    // singleton clause.
    SubstitutionResult sub = substitute(expr, mapping, packs, st.target_info());
    NodePtr atom = (sub.ok && sub.tree) ? std::move(sub.tree)
                                          : deep_copy(expr);
    return atomic_form(expr, std::move(atom), in_concept);
}

// Returns true when every clause of `q` shares at least one atom
// with every clause of `p`. Used twice: once with (p_DNF, q_CNF) to
// check "p subsumes q", once swapped for the reverse direction.
bool p_subsumes_q(const NormalForm& p_dnf, const NormalForm& q_cnf) {
    for (const Clause& pi : p_dnf.clauses) {
        for (const Clause& qj : q_cnf.clauses) {
            bool shared = false;
            for (const Atom& pa : pi) {
                for (const Atom& qa : qj) {
                    if (atoms_equivalent(pa, qa)) { shared = true; break; }
                }
                if (shared) break;
            }
            if (!shared) return false;
        }
    }
    return true;
}

// Trivially-true constraint: DNF = {{}} (single empty conjunct),
// CNF = {} (no disjunctive clauses). Reusable helpers so the null-
// constraint case in `is_more_constrained` is symmetric.
NormalForm true_dnf() {
    NormalForm out;
    out.clauses.push_back(Clause{});
    return out;
}
NormalForm true_cnf() {
    return NormalForm{};
}

}  // namespace


namespace {
// The normal form of a declaration's associated constraints: the head
// root and the trailing root as the conjunction `head && trailing`
// ([temp.constr.decl]/3) — the `&&` distributes in DNF and
// concatenates in CNF, exactly as a written `&&` does in `normalize`.
NormalForm normalize_associated(const AssociatedConstraints& c,
                                const SubstitutionMap& mapping,
                                const SubstitutionPackMap& packs,
                                SymbolTable& st, const Scope* scope,
                                NF mode) {
    const bool top = false;
    if (!c.head && !c.trailing)
        return mode == NF::DNF ? true_dnf() : true_cnf();
    if (!c.trailing)
        return normalize(*c.head, mapping, packs, st, scope, mode, 0, top);
    if (!c.head)
        return normalize(*c.trailing, mapping, packs, st, scope, mode, 0, top);
    NormalForm l = normalize(*c.head, mapping, packs, st, scope, mode, 1, top);
    NormalForm r = normalize(*c.trailing, mapping, packs, st, scope, mode, 1, top);
    return combine(std::move(l), std::move(r), /*distribute=*/mode == NF::DNF);
}

thread_local long g_cut_evaluations = 0;

// The arguments of the mapping, by the names of their parameters, as a part of a key.
void append_mapping_key(const SubstitutionMap& mapping, const SubstitutionPackMap& packs, std::string& key) {
    std::map<std::string_view, std::vector<const Node*>> by_name(packs.begin(), packs.end());
    for (const auto& [name, argument] : mapping) by_name[name].push_back(argument);
    for (const auto& [name, arguments] : by_name) {
        key.append(name);
        for (const Node* a : arguments) {
            key += '=';
            if (a) semantics::append_structural_key(*a, key);
        }
        key += ';';
    }
}
}  // namespace

namespace {
// Binds the parameters `params` to names that say their positions, a pack to as many of them as it has
// elements in `packs`: `T` of one template and `U` of the other are one name in the normal forms
// ([temp.func.order]/6.4), and `T` and `U` of `pr<T, U>` stay two names for `pr<int, int>`.
void name_by_position(const Node& params, SubstitutionMap& mapping, SubstitutionPackMap& packs,
                      std::vector<NodePtr>& names, SymbolTable& st) {
    const auto named = [&](std::string text) {
        auto n = std::make_unique<Node>();
        n->kind = NodeKind::NameRef;
        n->text = st.intern(text);
        n->is_dependent = true;
        names.push_back(std::move(n));
        return static_cast<const Node*>(names.back().get());
    };
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        const Node* const name = params.children[i] ? ast_helpers::template_param_name_node(*params.children[i]) : nullptr;
        if (!name) continue;
        const std::string position = "template-parameter-" + std::to_string(i);
        if (const auto pack = packs.find(name->text); pack != packs.end()) {
            for (std::size_t k = 0; k < pack->second.size(); ++k)
                pack->second[k] = named(position + "-" + std::to_string(k));
        } else {
            mapping[name->text] = named(position);
        }
    }
}
}  // namespace

bool is_more_constrained(const AssociatedConstraints& constraint_a,
                          const SubstitutionMap& mapping_a,
                          const SubstitutionPackMap& packs_a,
                          const AssociatedConstraints& constraint_b,
                          const SubstitutionMap& mapping_b,
                          const SubstitutionPackMap& packs_b,
                          SymbolTable& st,
                          const Scope* scope,
                          const Node* params_a,
                          const Node* params_b) {
    if (!constraint_b) return static_cast<bool>(constraint_a);
    if (!constraint_a) return false;
    if (params_a && params_b) {
        std::vector<NodePtr> names;
        SubstitutionMap of_a = mapping_a, of_b = mapping_b;
        SubstitutionPackMap packs_of_a = packs_a, packs_of_b = packs_b;
        name_by_position(*params_a, of_a, packs_of_a, names, st);
        name_by_position(*params_b, of_b, packs_of_b, names, st);
        return is_more_constrained(constraint_a, of_a, packs_of_a, constraint_b, of_b, packs_of_b, st, scope);
    }
    // One use of an iterator type orders the same specialisations of its traits many times over.
    const InstanceRegistry* const registry = st.instance_registry();
    const auto known_so_far = [&] { return registry->entries().size() + st.all_decls().size(); };
    std::string key;
    if (registry) {
        if (st.constraint_orders_instances != known_so_far()) {
            st.constraint_orders.clear();
            st.constraint_orders_instances = known_so_far();
        }
        for (const void* p : {static_cast<const void*>(scope), static_cast<const void*>(constraint_a.head),
                              static_cast<const void*>(constraint_a.trailing), static_cast<const void*>(constraint_b.head),
                              static_cast<const void*>(constraint_b.trailing)})
            key += std::to_string(reinterpret_cast<std::uintptr_t>(p)) + ':';
        append_mapping_key(mapping_a, packs_a, key);
        append_mapping_key(mapping_b, packs_b, key);
        if (const auto known = st.constraint_orders.find(key); known != st.constraint_orders.end()
            && (!known->second.question || known->second.question == DecltypeAnswersKept::question())) return known->second.more;
    }
    const long cuts = g_cut_evaluations, undecided = undecided_alias_pick_count();
    NormalForm a_dnf = normalize_associated(constraint_a, mapping_a, packs_a,
                                            st, scope, NF::DNF);
    NormalForm a_cnf = normalize_associated(constraint_a, mapping_a, packs_a,
                                            st, scope, NF::CNF);
    NormalForm b_dnf = normalize_associated(constraint_b, mapping_b, packs_b,
                                            st, scope, NF::DNF);
    NormalForm b_cnf = normalize_associated(constraint_b, mapping_b, packs_b,
                                            st, scope, NF::CNF);
    const bool a_subsumes_b = p_subsumes_q(a_dnf, b_cnf);
    const bool b_subsumes_a = p_subsumes_q(b_dnf, a_cnf);
    const bool more = a_subsumes_b && !b_subsumes_a;
    // An order that an undecided alias had a part in stands for the rest of the question (deduce.h) alone.
    const bool open = cuts != g_cut_evaluations || undecided != undecided_alias_pick_count();
    if (registry && (!open || DecltypeAnswersKept::question()) && st.constraint_orders_instances == known_so_far())
        st.constraint_orders[std::move(key)] = {more, open ? DecltypeAnswersKept::question() : 0};
    return more;
}

// Does `x = y` call a private or protected `operator=` that `from` may name? The traits, which ask from
// no class, refuse it.
static bool assigns_by_a_member_open_to(const Node& e, SymbolTable& st, const Scope* scope, const Scope* from) {
    if (!from || e.kind != NodeKind::BinaryOp || e.punct_id != PunctuatorId::Assign || e.children.size() != 2
        || !e.children[0] || !e.children[1]) return false;
    const Declaration* selected = nullptr;
    PickProbe probe;
    (void)try_member_operator(st, {e.children[0].get(), e.children[1].get()}, scope, "operator=", nullptr, nullptr, &probe,
                              &selected, st.instance_registry());
    const NodePtr object = selected && !probe.undecided && !probe.ambiguous
        ? infer_type(*e.children[0], st, scope, st.instance_registry()) : nullptr;
    const Declaration* const cls = object ? class_decl_for_type(*object, st, scope, st.instance_registry()) : nullptr;
    return cls && deleted_or_inaccessible(selected, &st.root(), cls, st) && !deleted_or_inaccessible(selected, from, cls, st);
}

// The template of a class, of variables or of aliases that `tid` names, null when it is not known.
static const Declaration* named_type_or_variable_template(const Node& tid, SymbolTable& st, const Scope* scope) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2 || !tid.children[0]
        || !tid.children[1]) return nullptr;
    const Node& name = *tid.children[0];
    const Declaration* d = name.resolved_decl;
    if (!d && name.kind == NodeKind::QualifiedName && !name.children.empty() && name.children.back()) {
        d = name.children.back()->resolved_decl;
        const Declaration* const cls = !d && name.children.size() == 2 && name.children[0]
                && name.children.back()->kind == NodeKind::NameRef
            ? class_instance_for_type(*name.children[0], st, scope, st.instance_registry()) : nullptr;
        if (cls) {
            const ClassMembers members = class_member_lookup(*cls, *name.children.back(), st);
            if (members.found && !members.unknown && members.found->size() == 1) d = members.found->front();
        }
    }
    return d && (d->kind == DeclKind::Type || d->kind == DeclKind::Variable) ? d : nullptr;
}

// The type that the alias template `d` stands for, null for any other template.
static const Node* target_of_alias_template(const Declaration* d) {
    return d && d->is_template && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
}

// Is a template in `n` constrained, or one behind an alias template in it?
static bool names_constrained_template(const Node& n, SymbolTable& st, const Scope* scope, int depth = 0) {
    if (const Declaration* const d = named_type_or_variable_template(n, st, scope)) {
        if (d->associated_constraints()) return true;
        const Node* const target = depth < 16 ? target_of_alias_template(d) : nullptr;
        if (target && names_constrained_template(*target, st, d->owning_scope, depth + 1)) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && names_constrained_template(*c, st, scope, depth); });
}

bool class_constraints_fail(const Node& tid, SymbolTable& st, const Scope* scope) {
    const Declaration* const d = named_type_or_variable_template(tid, st, scope);
    if (!d) return false;
    if (template_constraints_fail(*d, *tid.children[1], st, scope)) return true;
    // `A<T>` is what `using A = S<T>;` stands for, with its arguments put in ([temp.alias]/2).
    const Node* const target = target_of_alias_template(d);
    if (!target || tree_has_dependent_name_ref(tid) || !names_constrained_template(*target, st, d->owning_scope)) return false;
    static thread_local int depth = 0;
    if (depth > 16) return false;
    ++depth;
    const NodePtr denoted = alias_reduce_hook(st)(tid);
    const std::function<bool(const Node&)> fails = [&](const Node& n) {
        return (n.kind == NodeKind::TemplateId && class_constraints_fail(n, st, scope))
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && fails(*c); }); };
    const bool fail = denoted && fails(*denoted);
    --depth;
    return fail;
}

std::string constraints_not_satisfied(const Node& tid, const SymbolTable& st) {
    // (An alias is spelled as what it stands for.)
    const Node* head = ast_helpers::child_at(tid, 0);
    if (head && head->kind == NodeKind::QualifiedName && !head->children.empty()) head = head->children.back().get();
    std::string name(head ? head->text : std::string_view{});
    const Node* const args = ast_helpers::child_at(tid, 1);
    for (std::size_t i = 0; args && i < args->children.size(); ++i) {
        name += i ? ", " : "<";
        if (!args->children[i] || !canonical::spell(*args->children[i], name, st.target_info())) name += "...";
    }
    return "the associated constraints of '" + name + (args && !args->children.empty() ? ">" : "") + "' are not satisfied";
}

// See constraint.h.
const Node* unconverted_template_argument(const Node& tid, SymbolTable& st, const Scope* scope, NodePtr* parameter) {
    const Declaration* const d = named_type_or_variable_template(tid, st, scope);
    const Node* const td = d && d->is_template ? d->template_decl_node.get() : nullptr;
    const Node* const params = td && td->kind == NodeKind::TemplateDecl ? ast_helpers::child_at(*td, 0) : nullptr;
    const Node& args = *tid.children[tid.children.size() < 2 ? 0 : 1];
    if (!params || args.kind != NodeKind::TemplateArgList) return nullptr;
    const auto takes_a_value = [](const NodePtr& p) {
        return p && p->kind == NodeKind::TemplateNonTypeParam && !p->children.empty() && p->children[0]; };
    if (std::none_of(params->children.begin(), params->children.end(), takes_a_value)) return nullptr;
    const Scope* const written = st.scope_for(td);
    for (std::size_t i = 0, k = 0; i < params->children.size() && k < args.children.size(); ++i) {
        const NodePtr& p = params->children[i];
        if (!p) return nullptr;
        for (bool first = true; k < args.children.size() && (first || p->is_pack); first = false, ++k) {
            const Node* const a = args.children[k].get();
            if (!a || a->kind == NodeKind::PackExpansion) return nullptr;
            if (!takes_a_value(p)) continue;
            const Node* type = p->children[0].get();
            NodePtr made;
            if (tree_has_dependent_name_ref(*type)) {   // `template<class T, T value>`
                SubstitutionMap mapping;
                SubstitutionPackMap packs;
                std::vector<NodePtr> storage;
                if (tree_has_dependent_name_ref(args)
                    || !build_concept_arg_mapping(*d, args, {}, {}, storage, mapping, packs, st, scope)) continue;
                SubstitutionResult of = substitute(*type, mapping, packs, st.target_info());
                if (!of.ok || !of.tree) continue;
                made = std::move(of.tree);
                type = made.get();
            }
            // The value of an enumerator may already stand for its name.
            if (enum_decl_of_type_node(type, false, st, written ? written : scope) && semantics::is_template_arg_literal(*a)) continue;
            if (!overload_internal::constant_does_not_convert(*a, *type, st, scope, written ? written : scope)) continue;
            if (parameter) *parameter = made ? std::move(made) : deep_copy(*type);
            return a;
        }
    }
    return nullptr;
}

// Is the template-id `type`, or what the alias `type` stands for, one whose specialization is ambiguous? Then that node.
static const Node* ambiguous_specialization(const Node* type, SymbolTable& st, const Scope* scope, DeclKind of) {
    const Node* const written = type;
    NodePtr denoted;
    if (of == DeclKind::Type) {
        for (type = ast_helpers::peel_cv(type); type && type->kind == NodeKind::ArrayType;)
            type = ast_helpers::peel_cv(ast_helpers::child_at(*type, 0));
        if (type && (type->kind == NodeKind::NameRef || type->kind == NodeKind::QualifiedName))
            type = ast_helpers::peel_cv(peel_type_alias_chain(type, st, scope, st.instance_registry()));
        if (type && type->kind == NodeKind::QualifiedName && !type->children.empty()) type = type->children.back().get();
        // `X<char>` with `template <class T> using X = Two<T, int>;`
        const Declaration* const named = type && !tree_has_dependent_name_ref(*type) ? named_type_or_variable_template(*type, st, scope) : nullptr;
        if (named && named->is_template && named->ast_node && ast_helpers::alias_target_of(*named->ast_node)) {
            denoted = alias_reduce_hook(st)(*type);
            type = denoted.get();
        }
    }
    if (!type || type->kind != NodeKind::TemplateId || tree_has_dependent_name_ref(*type)) return nullptr;
    const Declaration* const d = named_type_or_variable_template(*type, st, scope);
    const Node* const td = d && d->kind == of && d->is_template ? d->template_decl_node.get() : nullptr;
    const Node* const params = td && td->kind == NodeKind::TemplateDecl ? ast_helpers::child_at(*td, 0) : nullptr;
    // (One in a class template has to know the instance around it.)
    if (!params || (d->owning_scope && d->owning_scope->kind == ScopeKind::Class) || st.specializations_of(d).size() < 2) return nullptr;
    const NodePtr filled = complete_defaulted_template_args(*type, st.target_info());
    const Node& args = *(filled ? *filled : *type).children[1];
    const bool pack = !params->children.empty() && params->children.back() && params->children.back()->is_pack;
    if (pack ? args.children.size() + 1 < params->children.size() : args.children.size() != params->children.size()) return nullptr;
    std::vector<const Node*> requested;
    for (const NodePtr& a : args.children) {
        if (!a || a->kind == NodeKind::PackExpansion) return nullptr;
        requested.push_back(a.get());
    }
    const SpecMatch pick = select_specialization(st, *const_cast<Declaration*>(d), requested);
    return pick.ambiguous && !pick.unproven && !pick.undecided && !pick.constraint_undecided ? written : nullptr;
}

// See constraint.h.
const Node* ambiguous_class_specialization(const Node* type, SymbolTable& st, const Scope* scope) {
    return ambiguous_specialization(type, st, scope, DeclKind::Type);
}

const Node* ambiguous_specialization_in(const Node& n, SymbolTable& st, const Scope* scope, bool declared) {
    const auto complete = [&](const Node* type) { return ambiguous_class_specialization(type, st, scope); };
    switch (n.kind) {
        case NodeKind::VarDecl:
            return declared ? nullptr : complete(ast_helpers::child_at(n, 0));
        case NodeKind::SizeofType: case NodeKind::TypeidExpr:
            return complete(ast_helpers::child_at(n, 0));
        case NodeKind::NewExpr:   // the arguments of a placement are in front
            return complete(ast_helpers::child_at(n, n.is_pack ? 1 : 0));
        case NodeKind::BaseSpec:
            return n.children.empty() ? nullptr : complete(n.children.back().get());
        case NodeKind::CallExpr:
            return complete(ast_helpers::child_at(n, 0));
        case NodeKind::QualifiedName:
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
                if (const Node* const found = complete(n.children[i].get())) return found;
            return nullptr;
        case NodeKind::FuncDef: {
            if (const Node* const found = complete(ast_helpers::child_at(n, 0))) return found;
            for (const NodePtr& part : n.children)
                for (std::size_t i = 0; part && part->kind == NodeKind::ParamList && i < part->children.size(); ++i)
                    if (const Node* const p = part->children[i].get(); p && p->kind == NodeKind::ParamDecl)
                        if (const Node* const found = complete(ast_helpers::child_at(*p, 0))) return found;
            return nullptr;
        }
        case NodeKind::TemplateId:
            return ambiguous_specialization(&n, st, scope, DeclKind::Variable);
        default:
            return nullptr;
    }
}

// See constraint.h.
bool template_constraints_fail(const Declaration& of, const Node& args, SymbolTable& st, const Scope* scope) {
    const Declaration* const d = &of;
    if (!d->is_template || !d->template_decl_node || tree_has_dependent_name_ref(args)) return false;
    AssociatedConstraints constraints = d->associated_constraints();
    // The trailing requires-clause of a function may name its parameters.
    if (d->kind == DeclKind::Function) constraints.trailing = nullptr;
    if (!constraints) return false;
    // A constraint that names the class itself.
    static thread_local int depth = 0;
    if (depth > 16) return false;
    ++depth;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    std::vector<NodePtr> storage;
    bool fail = false;
    if (build_concept_arg_mapping(*d, args, {}, {}, storage, mapping, packs, st, scope)) {
        // `requires (sizeof(T) <= limit())` calls the static member of the class that the template is in.
        const Scope* const written = st.scope_for(d->template_decl_node);
        const SubstitutionContext written_in(written ? written : d->owning_scope);
        const ConstraintResult r = evaluate_associated_constraints(constraints, mapping, packs, st, scope);
        fail = !r.satisfied && !r.undecided;
    }
    --depth;
    return fail;
}

// #2845 — see constraint.h. The sibling layout is the one
// `eval_requires_expr` below consumes (its header comment lists it).
std::size_t requirement_extent(const Node& body, std::size_t i) {
    const std::size_t size = body.children.size();
    if (i >= size) return 0;
    const Node* c = body.children[i].get();
    if (c && c->kind == NodeKind::TokenKw
        && (c->keyword_id == KeywordId::Typename
            || c->keyword_id == KeywordId::Requires)) {
        return i + 1 < size ? 2 : 1;
    }
    if (c && c->kind == NodeKind::Block) {
        std::size_t j = i + 1;
        if (j < size && body.children[j]
            && body.children[j]->kind == NodeKind::TokenKw
            && body.children[j]->keyword_id == KeywordId::Noexcept) {
            ++j;
        }
        if (j < size && body.children[j]
            && body.children[j]->kind == NodeKind::TokenPunct
            && body.children[j]->punct_id == PunctuatorId::Arrow) {
            ++j;
            if (j < size && body.children[j]
                && body.children[j]->kind == NodeKind::ExprStmt) {
                ++j;
            }
        }
        return j - i;
    }
    return 1;
}

// A requirement is asked within `deep` others of its kind. The stack of the compiler has room for so many: each one is an
// overload resolution with all that it asks, of types that may grow from one to the next.
static void refuse_too_deep(int deep, const Node& at) {
    if (deep >= std::min(instantiation_depth_cap(), 200)) throw EndlessConstraint{at.start_loc, at.tu_index, true};
}

// Has its value back at the end of the block, by an exception too.
template <class T> class Restored {
public:
    explicit Restored(T& value) : value_(value), kept_(value) {}
    ~Restored() { value_ = kept_; }
    Restored(const Restored&) = delete;
    Restored& operator=(const Restored&) = delete;
private:
    T& value_;
    T kept_;
};

namespace {

// An answer that is not final. Within one question (deduce.h, `DecltypeAnswersKept`) it is the same
// each time: no class is made and no name is bound meanwhile.
struct OpenAnswer {
    bool satisfied = false;
    bool undecided = false;
    bool waits = false, guesses = false, nameless = false;   // counted again for whoever asks
};
struct OpenAssociated {
    ConstraintResult result;
    bool waits = false, guesses = false, nameless = false;
};
struct OpenAnswers {
    unsigned long question = 0;
    std::size_t instances = 0;
    std::unordered_map<std::string, OpenAnswer> known;
    std::unordered_map<std::string, OpenAssociated> associated;   // `evaluate_associated_constraints`
};

struct SatisfactionCache {
    const SymbolTable* st = nullptr;
    std::unordered_map<std::string, bool> satisfied;
    OpenAnswers open;
    std::unordered_map<std::string, Scope*> parameter_scopes;   // `one_parameter_scope`
    std::unordered_map<std::string, std::unique_ptr<Node>> questions;   // `expression_well_formed`
    struct KeptRefusal { bool refused = false, waits = false; std::size_t instances = 0; };
    std::unordered_map<std::string, KeptRefusal> refusals;   // `kept_refusal`
    struct Associated { ConstraintResult result; std::size_t instances = 0; };
    std::unordered_map<std::string, Associated> associated;   // `evaluate_associated_constraints`
};

SatisfactionCache& satisfaction_cache() {
    static thread_local SatisfactionCache cache;
    return cache;
}
SatisfactionCache& satisfaction_cache(const SymbolTable& st) {
    SatisfactionCache& cache = satisfaction_cache();
    if (cache.st != &st) {
        cache = SatisfactionCache{};
        cache.st = &st;
    }
    return cache;
}

// The answers of the question that is open now; those of another one, or from before the last instance, are gone.
OpenAnswers& open_answers(SymbolTable& st) {
    OpenAnswers& open = satisfaction_cache(st).open;
    const std::size_t instances = st.instance_registry() ? st.instance_registry()->entries().size() : 0;
    if (open.question != DecltypeAnswersKept::question() || open.instances != instances) {
        open.known.clear();
        open.associated.clear();
        open.question = DecltypeAnswersKept::question();
        open.instances = instances;
    }
    return open;
}

// Is `n` a type whose names are all bound to their declarations? `expression`: a `decltype` in it calls or has an
// operator, whose functions are looked up in the namespace that asks.
bool every_name_is_bound(const Node& n, bool& expression) {
    switch (n.kind) {
        case NodeKind::NameRef:
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
        case NodeKind::TemplateId:
        case NodeKind::TemplateArgList:
        case NodeKind::QualifiedName:
        case NodeKind::IntegerLit:
        case NodeKind::BoolLit:
        case NodeKind::DecltypeExpr:
        case NodeKind::ArgList:
            break;
        case NodeKind::UnaryOp:
        case NodeKind::CallExpr:
            if (n.kind == NodeKind::CallExpr && (n.children.empty() || !n.children[0] || n.children[0]->kind == NodeKind::NameRef)) return false;
            expression = true;
            break;
        default:
            return false;
    }
    if (n.kind == NodeKind::QualifiedName && n.resolved_decl) return true;
    if (n.kind == NodeKind::NameRef && !n.resolved_decl) return false;
    return std::all_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return !c || every_name_is_bound(*c, expression); });
}

std::string address(const void* p) { return std::to_string(reinterpret_cast<std::uintptr_t>(p)); }

// What the satisfaction of `constraint` depends on, a concept (`Declaration`) or a requires-expression
// (its node and serial): empty when an argument is dependent.
std::string satisfaction_key(std::string constraint, const SubstitutionMap& mapping,
                             const SubstitutionPackMap& packs, const Scope* scope) {
    std::vector<std::string> parts;
    // Satisfaction does not depend on the place that asks; a name still to
    // be looked up does.
    bool closed = true, expression = false;
    const auto add = [&](std::string_view name, const Node* arg) {
        if (!arg || tree_has_dependent_name_ref(*arg)) return false;
        closed = closed && every_name_is_bound(*arg, expression);
        std::string part(name);
        part += '=';
        append_node_shape(*arg, part);
        parts.push_back(std::move(part));
        return true;
    };
    for (const auto& [name, arg] : mapping) {
        if (!add(name, arg)) return {};
    }
    for (const auto& [name, args] : packs) {
        parts.push_back(std::string(name) + "...");
        for (std::size_t i = 0; i < args.size(); ++i) {
            // `T` and 0 are not the parameter `T0`: no name has a `#`.
            if (!add(std::string(name) + '#' + std::to_string(i), args[i])) return {};
        }
    }
    std::sort(parts.begin(), parts.end());
    const Scope* place = closed && !expression ? nullptr : scope;
    while (closed && place && place->kind != ScopeKind::Namespace && place->kind != ScopeKind::Class) place = place->parent;
    std::string key = std::move(constraint) + '|' + address(place);
    for (const std::string& part : parts) key += '|' + part;
    return key;
}

// The name behind the references, pointers and cv of `type`.
const Node* innermost_name(const Node& type) {
    const Node* t = &type;
    while ((t->kind == NodeKind::ReferenceType || t->kind == NodeKind::PointerType || t->kind == NodeKind::QualifiedType)
           && !t->children.empty() && t->children[0]) t = t->children[0].get();
    return t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName ? t : nullptr;
}

// `arg` with `type` in place of the name behind its references, pointers and cv.
NodePtr with_innermost_name(const Node& arg, const Node& type) {
    NodePtr out = deep_copy(arg);
    NodePtr* at = &out;
    while (innermost_name(**at) != at->get()) at = &(*at)->children[0];
    *at = deep_copy(type);
    return out;
}

// Does `n` make an object of a class template whose arguments are not deduced yet: `Box(dv<T>())`?
bool makes_undeduced_class(const Node& n, const Scope* scope) {
    return ((n.kind == NodeKind::CallExpr || n.kind == NodeKind::NewExpr) && !n.children.empty() && n.children[0]
            && semantics::is_undeduced_class(*n.children[0], scope))
        || std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && makes_undeduced_class(*c, scope); });
}

bool answer_decltypes(NodePtr& slot, SymbolTable& st, const Scope* scope);
bool holds_decltype(const Node& n);

// The type that the argument `arg` is, behind its aliases.
const Node& type_of_argument(const Node& arg, SymbolTable& st, const Scope* scope) {
    const Node* const named = innermost_name(arg);
    const Node* const type = named ? peel_type_alias_chain(named, st, scope, st.instance_registry()) : nullptr;
    return type ? *type : arg;
}

// Is a `decltype` in `n` written in the head of a template: `class X = decltype((dv<T>(), 0))`? The functions in it are looked
// up there, not at the call (`substitute_template_param_default`).
bool written_in_a_template_head(const Node& n) {
    return (n.kind == NodeKind::DecltypeExpr && n.decltype_definition_scope
            && n.decltype_definition_scope->kind == ScopeKind::TemplateParams)
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && written_in_a_template_head(*c); });
}

// Does `n` hold a name that means nothing yet, or a variable of a template: `decltype(x)` after `for (auto&& x : rg)`? In the
// template it never has a type, and the names of an instance are bound in the next round.
bool holds_unbound_name(const Node& n) {
    if (n.kind == NodeKind::NameRef)
        return !n.resolved_decl || (n.resolved_decl->kind == DeclKind::Variable && scope_inside_template(n.resolved_decl->owning_scope));
    if (n.kind == NodeKind::QualifiedName) return false;
    const std::size_t count = n.kind == NodeKind::MemberAccess ? 1 : n.children.size();
    return std::any_of(n.children.begin(), n.children.begin() + std::min(count, n.children.size()),
                       [](const NodePtr& c) { return c && holds_unbound_name(*c); });
}

// Does `n` make an object of a class that no guide gives, `P('a', 1)` with one parameter `T` for both?
bool deduces_no_class(const Node& n, SymbolTable& st, const Scope* scope) {
    return (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0] && semantics::is_undeduced_class(*n.children[0], scope)
            && construction_provably_ill_formed(st, n, scope))
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && deduces_no_class(*c, st, scope); });
}

// Is the argument `decltype(Box(x))` or `Box<decltype(id(x))>`, or an alias of one?
bool is_type_of_an_expression(const Node& arg, SymbolTable& st, const Scope* scope) {
    const Node& type = type_of_argument(arg, st, scope);
    return (holds_decltype(type) || makes_undeduced_class(type, scope)) && !tree_has_dependent_name_ref(type)
        && !written_in_a_template_head(type);
}

bool holds_type_of_an_expression(const SubstitutionMap& mapping, const SubstitutionPackMap& packs, SymbolTable& st, const Scope* scope) {
    const auto is = [&](const Node* arg) { return arg && is_type_of_an_expression(*arg, st, scope); };
    return std::any_of(mapping.begin(), mapping.end(), [&](const auto& m) { return is(m.second); })
        || std::any_of(packs.begin(), packs.end(), [&](const auto& p) { return std::any_of(p.second.begin(), p.second.end(), is); });
}

// Puts the types in for such arguments: `Box<char>` for `decltype(Box(x))`. `waits`: one of them has no type yet, because
// `x` has none before an instance is made (#3552): a constraint that reads such an argument has no value, and a call is
// not ranked by it. True where an argument has changed.
bool name_types_of_expressions(SubstitutionMap& mapping, SubstitutionPackMap& packs, std::vector<NodePtr>& storage,
                               SymbolTable& st, const Scope* scope, bool& waits) {
    bool changed = false;
    const auto name = [&](const Node*& arg) {
        if (!arg || !is_type_of_an_expression(*arg, st, scope)) return;
        const Node& of = type_of_argument(*arg, st, scope);
        NodePtr out = deep_copy(of);
        const bool deduces = makes_undeduced_class(of, scope);
        if (deduces && (!semantics::deduce_classes_in(st, *out, scope) || makes_undeduced_class(*out, scope))) {
            waits = waits || !deduces_no_class(*out, st, scope);   // (A default that is ill-formed removes the function.)
            return;
        }
        if (!answer_decltypes(out, st, scope)) {
            // `decltype(b)` of an `auto b = Box(h.t);` that has no type yet. In the last round nobody knows it.
            const InstanceRegistry* const registry = st.instance_registry();
            const bool later = registry && !registry->arguments_are_final();
            if (later && !holds_unbound_name(of)) registry->note_argument_without_verdict();   // (It costs a round.)
            waits = waits || deduces || later;
            return;
        }
        storage.push_back(&of != arg ? with_innermost_name(*arg, *out) : std::move(out));
        arg = storage.back().get();
        changed = true;
    };
    for (auto& [parameter, arg] : mapping) name(arg);
    for (auto& [parameter, args] : packs)
        for (const Node*& arg : args) name(arg);
    return changed;
}

// Is `type`, through its aliases, a member of a class that is still to be instantiated:
// `vector<int>::iterator` before there is `vector<int>`? The class is asked for.
bool names_member_of_class_to_be_made(const Node& type, SymbolTable& st, const Scope* scope) {
    const Node* const name = innermost_name(type);
    const Node* const named = name ? peel_type_alias_chain(name, st, scope, st.instance_registry()) : nullptr;
    return named && !tree_has_dependent_name_ref(*named) && qualified_name_head_unmaterialized(*named, st, scope)
        && request_class_instance(*named->children[named->children.size() - 2], st);
}

bool names_type_not_known_yet(const SubstitutionMap& mapping, const SubstitutionPackMap& packs, SymbolTable& st,
                              const Scope* scope) {
    // `has<size_of_t, int>`: a template is no type, and what its alias names is asked with the arguments it gets.
    const auto names_template = [](const Node& n) {
        const Node* const leaf = n.kind == NodeKind::QualifiedName && !n.children.empty() ? n.children.back().get() : &n;
        const Declaration* const d = n.resolved_decl ? n.resolved_decl : leaf ? leaf->resolved_decl : nullptr;
        return leaf && leaf->kind == NodeKind::NameRef && d && d->is_template; };
    const auto awaits = [&](const Node* arg) {
        return arg && !names_template(*arg) && ((type_awaits_arguments(*arg, st, scope) && has_untyped_decltype(*arg, st, scope))
                       || (names_member_of_class_to_be_made(*arg, st, scope) && !type_provably_ill_formed(*arg, st, scope))); };
    return std::any_of(mapping.begin(), mapping.end(), [&](const auto& m) { return awaits(m.second); })
        || std::any_of(packs.begin(), packs.end(), [&](const auto& p) {
               return std::any_of(p.second.begin(), p.second.end(), awaits); });
}

// The verdict that `evaluate` gives, computed once for each `key`. One that waits for an instance or a
// type, or was cut short, is not kept; the others stay what they are when the program grows ([temp.constr.atomic]/3).
template <class Evaluate>
ConstraintResult kept_satisfaction(const std::string& key, const Node& atom, const SubstitutionMap& mapping,
                                   const SubstitutionPackMap& packs, SymbolTable& st, const Scope* scope,
                                   const Evaluate& evaluate) {
    if (key.empty()) return evaluate();
    const auto& known = satisfaction_cache(st).satisfied;
    if (const auto hit = known.find(key); hit != known.end())
        return {hit->second, hit->second ? nullptr : &atom, false};
    const DecltypeAnswersKept one_question;
    if (const auto hit = open_answers(st).known.find(key); hit != open_answers(st).known.end()) {
        const OpenAnswer& a = hit->second;
        if (a.waits) note_class_request_waited_for();
        if (a.guesses) note_undecided_alias_pick();
        if (a.nameless) note_nameless_request();
        return {a.satisfied, a.satisfied ? nullptr : &atom, a.undecided};
    }
    // A satisfaction that depends on itself has no value. Asked again and again through four expressions
    // of one requirement, down to the limit of `eval_concept_id`, it never came to an end.
    static thread_local std::unordered_set<std::string> being_asked;
    if (!being_asked.insert(key).second) {
        note_cut_evaluation();
        return {true, nullptr, true};
    }
    const long cuts = g_cut_evaluations, undecided = undecided_alias_pick_count(), nameless = nameless_requests(),
        waits = class_requests_waited_for();
    ConstraintResult result = evaluate();
    being_asked.erase(key);
    // Nothing is known about `decltype(f().begin())` before the call has a type.
    if (!result.satisfied && !result.undecided && names_type_not_known_yet(mapping, packs, st, scope)) result.undecided = true;
    if (!result.undecided && cuts == g_cut_evaluations && undecided == undecided_alias_pick_count()
        && nameless == nameless_requests())
        satisfaction_cache(st).satisfied.emplace(key, result.satisfied);
    else if (cuts == g_cut_evaluations)
        open_answers(st).known.emplace(key, OpenAnswer{result.satisfied, result.undecided,
                                                     waits != class_requests_waited_for(),
                                                     undecided != undecided_alias_pick_count(),
                                                     nameless != nameless_requests()});
    return result;
}

// The scope `made` holds the parameters of a requirement for one evaluation. The evaluation that
// makes the same parameters in the same place again gets the first of these scopes: what is asked
// within it, a requirement of an operator's candidate, is the same question then.
Scope* one_parameter_scope(Scope* made, const SymbolTable& st) {
    if (!made) return nullptr;
    std::vector<std::string> parts;
    for (const auto& [name, declared] : made->by_name) {
        for (const Declaration* d : declared) {
            std::string part = std::string(name) + '=' + address(d->ast_node) + ':';
            if (d->synthesized_type) append_node_shape(*d->synthesized_type, part);
            parts.push_back(std::move(part));
        }
    }
    std::sort(parts.begin(), parts.end());
    std::string key = address(made->parent) + '|' + address(made->ast_node) + ':'
        + std::to_string(made->ast_node->serial);
    for (const std::string& part : parts) key += '|' + part;
    const auto [first, is_new] = satisfaction_cache(st).parameter_scopes.emplace(std::move(key), made);
    if (is_new) return made;
    if (made->parent && !made->parent->children.empty() && made->parent->children.back() == made)
        made->parent->children.pop_back();
    return first->second;
}

}  // namespace

// Contract in constraint.h.
const Scope* scope_in_instance(const Scope* written, const Scope* scope) {
    const auto innermost_class = [](const Scope* s) {
        while (s && s->kind != ScopeKind::Class) s = s->parent;
        return s && s->owning_decl ? s : nullptr;
    };
    const Scope* const from = innermost_class(written);
    const Scope* const to = innermost_class(scope);
    return from && to && from != to && !to->owning_decl->is_template
            && declared_class_name(*from->owning_decl) == declared_class_name(*to->owning_decl) ? to : written;
}

namespace {

// The scope that the function `call` names is looked up from, written in `written`: a member
// function is the one of the instance, `q(int)` for `int q(T);`.
const Scope* lookup_scope_of_call(const Node& call, const Scope* written, const Scope* scope) {
    const Node* name = call.children.empty() ? nullptr : call.children[0].get();
    if (name && name->kind == NodeKind::TemplateId && !name->children.empty()) name = name->children[0].get();
    if (!name || name->kind != NodeKind::NameRef) return written;
    const Scope* s = written;
    while (s && !s->find_direct(name->text)) s = s->parent;   // (also of a class around the class)
    if (!s || s->kind != ScopeKind::Class) return written;
    // The constraint of a member template is asked for where the member is called.
    const Scope* const member = scope_in_instance(written, current_substitution_scope());
    return member != written ? member : scope_in_instance(written, scope);
}

ConstraintResult eval_concept_id(const Node& tid,
                                   const SubstitutionMap& mapping,
                                   const SubstitutionPackMap& pack_mapping,
                                   SymbolTable& st, const Scope* scope) {
    if (tid.children.size() < 2) return {true, nullptr, true};
    const Declaration* cd = lookup_concept(*tid.children[0], scope);
    if (!cd) return {true, nullptr, true};
    const Node* ce = cd->associated_constraints().head;   // a concept's body
    if (!ce) return {true, nullptr, true};

    SubstitutionMap inner_mapping;
    SubstitutionPackMap inner_packs;
    std::vector<NodePtr> storage;   // keeps substituted args alive
    bool waits = false, guessed = false;
    if (!build_concept_arg_mapping(*cd, *tid.children[1], mapping, pack_mapping,
                                     storage, inner_mapping, inner_packs, st,
                                     scope, &waits, &guessed)) {
        return waits ? ConstraintResult{true, nullptr, true} : ConstraintResult{false, &tid};
    }
    bool class_waits = false;
    (void)name_types_of_expressions(inner_mapping, inner_packs, storage, st, scope, class_waits);
    ConstraintResult result = kept_satisfaction(satisfaction_key(address(cd), inner_mapping, inner_packs, scope), tid, inner_mapping, inner_packs, st, scope,
                             [&]() -> ConstraintResult {
        static thread_local int depth = 0;
        refuse_too_deep(depth, tid);
        const Restored<int> around(depth);
        ++depth;
        const Scope* const written = tid.requires_definition_scope;
        const SubstitutionContext written_in(written && !scope_of_a_concept(written)
            ? scope_in_instance(written, scope) : nullptr);
        ConstraintResult r = evaluate_constraint(*ce, inner_mapping, inner_packs, st, scope);
        if (class_waits) {
            note_class_request_waited_for();
            r.undecided = true;
        }
        return r;
    });
    // `C<value_t<I>>` with an alias read from a specialization that is taken on a guess: the type is one, too.
    if (guessed && !result.satisfied) result.undecided = true;
    return result;
}

bool is_type_shaped(NodeKind k) {
    return k == NodeKind::BuiltinType
        || k == NodeKind::NameRef
        || k == NodeKind::QualifiedName
        || k == NodeKind::PointerType
        || k == NodeKind::MemberPointerType
        || k == NodeKind::ReferenceType
        || k == NodeKind::ArrayType
        || k == NodeKind::QualifiedType
        || k == NodeKind::TemplateId
        || k == NodeKind::DecltypeExpr;
}

static bool names_a(std::string_view name, const Node& n) {
    return (n.kind == NodeKind::NameRef && n.text == name)
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_a(name, *c); });
}

// Build a synthetic scope that exposes the requires-expr's parameters
// (`requires(T x, U y) { … }`) as ordinary Variable Declarations so
// the same `infer_type` / `lookup_name_decl` path used by the rest of
// the compiler can answer "what's the type of `x`?" when evaluating
// a compound requirement's trailing concept-check. Each param's type
// is substituted against the outer mapping (so `T → int` lands
// concretely) and stashed on the synthetic Decl's `synthesized_type`
// slot. Returns null when the requires-expr has no parameters — the
// caller then evaluates against the outer scope directly.
Scope* synthesise_req_param_scope(const Node& re,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st,
                                    const Scope* outer) {
    Scope* synth = nullptr;
    auto get_synth = [&]() {
        if (!synth) {
            synth = st.make_scope(ScopeKind::Function,
                                   const_cast<Scope*>(outer), &re);
        }
        return synth;
    };
    // The scope also tells a lookup where the requirement is written.
    if (re.requires_definition_scope) get_synth();
    if (re.children.size() < 2) return synth;  // no params
    const Node& first = *re.children[0];

    // Helper — register a single (type, name) param. The type tree
    // is substituted through the outer mapping so dependent uses
    // (`T&`) land on the concrete arg type.
    auto add_param = [&](const Node& type_n, const Node& name_n,
                          const Node* ast_node) {
        if (name_n.kind != NodeKind::NameRef) return;
        SubstitutionResult sub = substitute(type_n, mapping, pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree) return;
        // c1_d — an alias in the substituted type names the aliased type
        // ([dcl.typedef]/2): `const remove_reference_t<T>& t` with `T = S`
        // is `const S& t`. Left as written, every operand check over `t`
        // took its permissive exit (`equality_comparable<S>` true for an
        // `S` with no `==`). Same reduction as the concept arguments'.
        reduce_alias_types_deep(sub.tree, st);
        // `decltype(*p)` of an earlier parameter `p`.
        if (has_decltype(*sub.tree)) reduce_decltype_types_deep(sub.tree, st, synth ? synth : outer);
        if (NodePtr collapsed = collapsed_reference_argument(*sub.tree, st, outer)) sub.tree = std::move(collapsed);
        adjust_parameter_type(sub.tree, st, outer);
        Declaration* pd = st.make_declaration(name_n.text, DeclKind::Variable,
                                                get_synth(), ast_node);
        // `K<decltype(f(t))>` for a `requires (const I& t)`: that `t` is another one. Nobody knows the type yet.
        if (has_decltype(*sub.tree) && names_a(name_n.text, *sub.tree)) return;
        pd->synthesized_type = std::move(sub.tree);
    };

    // Canonical shape: `requires(T& t, U u)` →
    // `ParenGroup{ParamList(ParamDecl…, ParamDecl…)}`. Walk each
    // ParamDecl child.
    if (first.kind == NodeKind::ParenGroup
        && !first.children.empty()
        && first.children[0]->kind == NodeKind::ParamList) {
        const Node& pl = *first.children[0];
        for (const NodePtr& pp : pl.children) {
            if (!pp || pp->kind != NodeKind::ParamDecl) continue;
            if (pp->children.size() < 2) continue;
            add_param(*pp->children[0], *pp->children[1], pp.get());
        }
        return synth;
    }

    // No other shape carries parameters: the parser decodes the
    // single bare-name `requires(T& t)` / `requires(T* p)` silhouette
    // (`Paren{BinaryOp(&|&&|*, T, t)}`) into the canonical ParamList
    // above (`requires-expr`, wave d08), so the `&`/`&&`-only
    // recognition this function used to carry for it is gone.
    return synth;
}

bool requires_parameter_provably_ill_formed(const Node& re, const SubstitutionMap& mapping,
                                            const SubstitutionPackMap& pack_mapping,
                                            SymbolTable& st, const Scope* scope) {
    if (re.children.size() < 2 || !re.children[0]
        || re.children[0]->kind != NodeKind::ParenGroup || re.children[0]->children.empty()
        || re.children[0]->children[0]->kind != NodeKind::ParamList) return false;
    const auto is_void = [](const Node* n) {
        while (n && n->kind == NodeKind::QualifiedType)
            n = n->children.empty() ? nullptr : n->children[0].get();
        return n && n->kind == NodeKind::BuiltinType && n->keyword_id == KeywordId::Void;
    };
    for (const NodePtr& p : re.children[0]->children[0]->children) {
        if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.empty()
            || !p->children[0]) continue;
        const Node& type = *p->children[0];
        if (type_provably_ill_formed_under(type, mapping, pack_mapping, st, scope, MemberWanted::Type)) return true;
        // `T t` with `T = void`, also in an instance body, which spells the
        // type; `(void)` itself declares no parameter.
        const bool named = p->children.size() > 1 && p->children[1] && !p->children[1]->text.empty();
        if (is_void(&type)) {
            if (named) return true;
        } else if (type.kind == NodeKind::NameRef || type.kind == NodeKind::QualifiedType) {
            SubstitutionResult sub = substitute(type, mapping, pack_mapping, st.target_info());
            if (sub.ok && is_void(sub.tree.get())) return true;
        }
    }
    return false;
}

// Where a requirement is written and where it is evaluated: a parameter or a local variable there hides a member.
struct RequirementScopes {
    const Scope* written;
    const Scope* evaluated;
    bool declare(std::string_view name) const {
        const auto from = [&](const Scope* s) {
            for (; s && s->kind != ScopeKind::Class && s->kind != ScopeKind::Namespace && s->kind != ScopeKind::Global;
                 s = s->parent)
                if (const auto* const found = s->find_direct(name); found && !found->empty()) return true;
            return false;
        };
        return from(written) || from(evaluated);
    }
};
void qualify_own_statics(Node& e, const Scope* in, SymbolTable& st, const RequirementScopes* requirement = nullptr);

// `make()` in a requirement of a member template of `View<R>`, which `written` is in: the `make` of the instance that
// is asked, whose type is no `R`.
void name_own_statics_of_instance(Node& e, const Scope* written, const Scope* scope, SymbolTable& st) {
    const Scope* in = scope_in_instance(written, current_substitution_scope());
    if (in == written) in = scope_in_instance(written, scope);
    const RequirementScopes requirement{written, scope};
    if (in != written) qualify_own_statics(e, in, st, &requirement);
}

// `v(t)` that is resolved names the `operator()`, and a copy of it only the name `v`. The type of such a call is asked
// through the object, so the copy names the variable again.
void name_called_objects(Node& e, const Scope* scope, SymbolTable& st) {
    Node* const callee = e.kind == NodeKind::CallExpr && !e.children.empty() ? e.children[0].get() : nullptr;
    if (callee && callee->kind == NodeKind::NameRef && !callee->resolved_decl && !callee->is_dependent && scope) {
        LookupRequest req;
        req.path = {callee->text};
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        const LookupResult found = lookup(st, req);
        Declaration* const object = const_cast<Declaration*>(found.candidates.size() == 1 ? found.candidates[0] : nullptr);
        if (object && object->kind == DeclKind::Variable && !object->is_template) callee->resolved_decl = object;
    }
    for (const NodePtr& c : e.children)
        if (c) name_called_objects(*c, scope, st);
}

// `{ expr } -> Concept[<args...>];` — verify the expression's
// inferred type satisfies the trailing concept. The expression is
// substituted against the outer mapping, then inferred against the
// requires-expr's parameter scope (`scope`); the inferred type slots
// in as the concept's FIRST argument, with any explicit `<args…>`
// trailing. Falls back to "satisfied" (no extra check) when the type
// can't be inferred — keeps the compound requirement's well-formedness
// gate as the conservative fallback.
ConstraintResult check_compound_result_type(const Node& expr,
                                  const Node& concept_ref,
                                  const SubstitutionMap& mapping,
                                  const SubstitutionPackMap& pack_mapping,
                                  SymbolTable& st, const Scope* scope, const Scope* definition_scope) {
    SubstitutionResult sub_expr = substitute(expr, mapping, pack_mapping, st.target_info());
    if (!sub_expr.ok || !sub_expr.tree) return {true, nullptr, true};
    name_own_statics_of_instance(*sub_expr.tree, definition_scope, scope, st);
    name_called_objects(*sub_expr.tree, scope, st);
    // [expr.prim.req.compound]: the implicit concept argument is
    // decltype((expression)), with the expression's cv and category.
    Node decltype_expr;
    decltype_expr.kind = NodeKind::DecltypeExpr;
    auto parens = std::make_unique<Node>();
    parens->kind = NodeKind::ParenExpr;
    parens->children.push_back(std::move(sub_expr.tree));
    decltype_expr.children.push_back(std::move(parens));
    NodePtr ty;
    const Node* const operand = ast_helpers::peel_parens(decltype_expr.children[0].get());
    if (operand->kind == NodeKind::CallExpr && !operand->children.empty() && operand->children[0]
        && operand->children[0]->is_destructor_name) {
        ty = std::make_unique<Node>();   // [expr.prim.id.dtor]/3
        ty->kind = NodeKind::BuiltinType;
        ty->keyword_id = KeywordId::Void;
        ty->start_loc = expr.start_loc;
        ty->end_loc = expr.end_loc;
    } else {
        ty = infer_decltype_type(decltype_expr, st, scope, st.instance_registry());
    }
    if (!ty) return {true, nullptr, true};
    SubstitutionResult sub_concept = substitute(concept_ref, mapping,
                                                pack_mapping, st.target_info());
    if (!sub_concept.ok || !sub_concept.tree) return {true, nullptr, true};
    const Node& concept_use = *sub_concept.tree;
    // Synthesise `Concept<ty, args...>` and evaluate as a concept-id.
    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = concept_ref.start_loc;
    tid->end_loc = concept_ref.end_loc;
    NodePtr name_copy;
    if (concept_use.kind == NodeKind::TemplateId
        && !concept_use.children.empty()) {
        name_copy = deep_copy(*concept_use.children[0]);
    } else {
        name_copy = deep_copy(concept_use);
    }
    tid->children.push_back(std::move(name_copy));
    auto args = std::make_unique<Node>();
    args->kind = NodeKind::TemplateArgList;
    args->start_loc = concept_ref.start_loc;
    args->end_loc = concept_ref.end_loc;
    args->children.push_back(std::move(ty));
    if (concept_use.kind == NodeKind::TemplateId
        && concept_use.children.size() >= 2) {
        for (const NodePtr& a : concept_use.children[1]->children) {
            if (!a) continue;
            NodePtr argument = deep_copy(*a);
            // `{ *i } -> same_as<decltype(i.c)&>`: over the parameters of the requires-expression.
            if (has_decltype(*argument) && !tree_has_dependent_name_ref(*argument)) {
                if (type_provably_ill_formed(*argument, st, scope)) return {false, &concept_ref, false};
                reduce_decltype_types_deep(argument, st, scope);
            }
            args->children.push_back(std::move(argument));
        }
    }
    tid->children.push_back(std::move(args));
    SubstitutionMap empty_m;
    SubstitutionPackMap empty_p;
    ConstraintResult cr = eval_concept_id(*tid, empty_m, empty_p, st, scope);
    return cr;
}

// #2846 — [expr.prim.req.compound]/1.2: `{ E } noexcept` is not
// satisfied when the substituted E is potentially-throwing. Answered
// TRUE ("known throwing") only for a throw-expression. A CALL is never
// decided here, even when its one callee is pinned: the parser keeps no
// trace of a literal `noexcept(false)` / `noexcept(0)` and drops every
// multi-token `noexcept(<expr>)` condition (absorb_exception_spec,
// rule_helpers.h), so a function with no recorded specification may
// still have been declared non-throwing, and the name-keyed
// NoexceptIndex the `noexcept(E)` operator folds with (#2701) would
// flip calls over an unrelated declaration of the same name. Anything
// but a throw-expression keeps the requirement satisfied.
bool compound_operand_known_throwing(const Node& expr) {
    const Node* e = &expr;
    while (e->kind == NodeKind::ParenExpr && e->children.size() == 1
           && e->children[0]) {
        e = e->children[0].get();
    }
    return e->kind == NodeKind::ThrowExpr;
}

// Walk a RequiresExpr's body. The body is a flat Block of sibling
// nodes; each requirement spans 1-3 consecutive siblings:
//
//   - `expr;`                  → single `ExprStmt(Expr)` sibling
//   - `typename Type;`         → `TokenKw(typename)` + `ExprStmt(Type)`
//   - `{ expr } -> Concept;`   → `Block(Expr)` + `TokenPunct(->)`
//                                  + `ExprStmt(Concept-id)`
//   - `requires <bool-expr>;`  → `TokenKw(requires)` + `ExprStmt(Expr)`
//
// The walker recognises each shape, substitutes its load-bearing
// sub-expressions via `substitute(..., mapping, pack_mapping)`, and
// uses the slice-6 `ok` flag as the well-formedness oracle. The
// compound requirement's trailing `-> Concept` clause runs the
// expression's inferred type through that concept — see
// `check_compound_result_type` and `synthesise_req_param_scope`.
// The scope with the members of the class or class template `d`.
const Scope* members_scope(const Declaration* d) {
    const Scope* body = d && d->kind == DeclKind::Type ? d->introduced_scope : nullptr;
    if (body && body->kind == ScopeKind::TemplateParams) {
        const auto child = std::find_if(body->children.begin(), body->children.end(),
            [](const Scope* c) { return c && c->kind == ScopeKind::Class; });
        body = child == body->children.end() ? nullptr : *child;
    }
    return body && body->kind == ScopeKind::Class && d->ast_node
        && d->ast_node->kind == NodeKind::ClassDecl ? body : nullptr;
}

// The same for one class; null for a template.
const Scope* class_body(const Declaration* d) {
    return d && !d->is_template && !d->template_decl_node ? members_scope(d) : nullptr;
}

// The declaration that the name of a type is pinned to, for a template-id its template.
const Declaration* declaration_named(const Node& type) {
    const Node* t = &type;
    while (t && !t->resolved_decl && !t->children.empty()
           && (t->kind == NodeKind::TemplateId || t->kind == NodeKind::QualifiedName))
        t = (t->kind == NodeKind::TemplateId ? t->children.front() : t->children.back()).get();
    return t ? t->resolved_decl : nullptr;
}

// The class of an object or a qualifier of type `type`; the template itself, whose members
// have the access of every instance's, while there is no instance.
const Declaration* class_for_access(const Node& type, SymbolTable& st, const Scope* scope) {
    const Node* t = &type;
    while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType))
        t = t->children.empty() ? nullptr : t->children[0].get();
    if (!t) return nullptr;
    // `remove_cv_t<I>::reference` is asked of one `I` by every candidate it is a parameter of.
    const InstanceRegistry* const registry = st.instance_registry();
    // Grows with every instance requested and with every one, or specialization, declared.
    const auto known_so_far = [&] { return registry->entries().size() + st.all_decls().size(); };
    std::string key;
    if (registry && t->kind == NodeKind::TemplateId && !tree_has_dependent_name_ref(*t)) {
        if (st.classes_for_access_instances != known_so_far()) {
            st.classes_for_access.clear();
            st.classes_for_access_instances = known_so_far();
        }
        key = std::to_string(reinterpret_cast<std::uintptr_t>(scope)) + ':' + std::to_string(t->tu_index) + ':';
        semantics::append_structural_key(*t, key);
        if (const auto known = st.classes_for_access.find(key); known != st.classes_for_access.end())
            return known->second;
    }
    // Only what stays is kept: a class, and a type that is no class. A template may still get an
    // instance, and where nothing was found a name may still be bound.
    const long cuts = g_cut_evaluations, undecided = undecided_alias_pick_count();
    const auto keep = [&](const Declaration* cls) {
        if (!key.empty() && cuts == g_cut_evaluations && undecided == undecided_alias_pick_count()
            && st.classes_for_access_instances == known_so_far())
            st.classes_for_access.emplace(std::move(key), cls);
        return cls;
    };
    // An alias is unfolded once here; asked with the alias, the lookup below would do it three times.
    NodePtr denoted;
    if (!key.empty() && template_id_names_alias_template(*t)) {
        denoted = deep_copy(*t);
        reduce_inferred_alias_ids(denoted, st);
        const Node* const type = denoted ? ast_helpers::peel_cv(denoted.get()) : nullptr;
        if (!type || (type->kind == NodeKind::TemplateId && template_id_names_alias_template(*type))) return nullptr;
        if (type->kind == NodeKind::PointerType || type->kind == NodeKind::BuiltinType
            || type->kind == NodeKind::MemberPointerType) return keep(nullptr);
        t = type;
    }
    const Declaration* const d = class_instance_for_type(*t, st, scope, registry);
    if (class_body(d)) return keep(d);
    return d && d->is_template && st.specializations_of(d).empty() && members_scope(d) ? d : nullptr;
}

bool all_provably_inaccessible(const Declaration& naming, const Node& name, SymbolTable& st,
                               const Scope* from, bool through_object) {
    ClassMembers members = class_member_lookup(naming, name, st);
    members.through_object = through_object;
    return members.found && !members.unknown
        && std::all_of(members.found->begin(), members.found->end(), [&](const Declaration* d) {
               return d && class_member_provably_inaccessible(naming, members, *d, from);
           });
}

// `object.m`, `p->m`: no declaration of `m` may be used in `from`.
bool member_access_provably_inaccessible(const Node& e, SymbolTable& st, const Scope* scope,
                                         const Scope* from) {
    if (!from || e.kind != NodeKind::MemberAccess || e.children.size() != 2 || !e.children[0]
        || !e.children[1] || tree_has_dependent_name_ref(*e.children[0])) return false;
    const Node* name = e.children[1].get();
    if (name->kind == NodeKind::TemplateId && !name->children.empty()) name = name->children[0].get();
    if (!name || name->kind != NodeKind::NameRef || !st.may_be_inaccessible(name->text)) return false;
    UnevaluatedOperandScope unevaluated(scope);
    const bool arrow = e.punct_id == PunctuatorId::Arrow;
    const NodePtr type = arrow ? arrow_pointer_type(*e.children[0], st, scope)
                               : infer_operand_type(*e.children[0], st, scope, st.instance_registry());
    const Node* const object = !type || !arrow ? type.get()
                             : type->children.empty() ? nullptr : type->children[0].get();
    const Declaration* const cls = object ? class_for_access(*object, st, scope) : nullptr;
    return cls && all_provably_inaccessible(*cls, *name, st, from, /*through_object=*/true);
}

// `::A::m` with its head bound to the global `A`: the resolver reads the head as a plain
// name. Null when `name` starts with no `::`; `known` is false when there is no one such `A`.
NodePtr bound_to_global_scope(const Node& name, SymbolTable& st, bool& known) {
    const Node* const head = name.kind == NodeKind::QualifiedName && !name.children.empty()
        ? name.children[0].get() : nullptr;
    if (!head || !(name.is_global_qualified || head->is_global_qualified)) return nullptr;
    const auto* const found = head->kind == NodeKind::NameRef ? st.root().find_direct(head->text) : nullptr;
    known = found && found->size() == 1;
    if (!known) return nullptr;
    NodePtr bound = deep_copy(name);
    bound->is_global_qualified = bound->children[0]->is_global_qualified = false;
    bound->children[0]->resolved_decl = found->front();
    return bound;
}

// `t<int>` with the template pinned, for the id `C::template t<int>`.
NodePtr id_of_member_template(const Node& id, const Declaration& member) {
    auto head = std::make_unique<Node>();
    head->kind = NodeKind::NameRef;
    head->text = member.name;
    head->resolved_decl = const_cast<Declaration*>(&member);
    auto type = std::make_unique<Node>();
    type->kind = NodeKind::TemplateId;
    type->children.push_back(std::move(head));
    type->children.push_back(deep_copy(*id.children[1]));
    return type;
}

// Does `name`, `A::B::m`, name a member of the class before the last `::`, looked for in
// that class (an instance, through aliases) and its bases, and is it what is wanted? A type is
// accessible from `from` ([expr.prim.req.type], [temp.deduct.general]/8). Undecided
// while the class has no instance, and for a class this cannot read.
using Named = MemberAnswer;
struct NamedMember {
    const Declaration* type = nullptr;   // the type it is, if it is one
    ClassMembers all;                    // what the lookup finds
};
// What `C::template a<int>` stands for when `a` is a member alias template; null otherwise.
NodePtr type_of_member_alias_id(const Node& id, const Declaration& member, SymbolTable& st) {
    const Node* const declared = member.template_decl_node ? template_wrapped_decl(*member.template_decl_node) : nullptr;
    if (!declared || declared->kind != NodeKind::UsingAliasDecl
        || id.kind != NodeKind::TemplateId || id.children.size() != 2 || !id.children[1]) return nullptr;
    NodePtr type = id_of_member_template(id, member);
    const NodePtr written = deep_copy(*type);
    reduce_inferred_alias_ids(type, st);
    return type && !types_equal(*type, *written) ? std::move(type) : nullptr;
}

// The type `C::template t<int>`, whose template is `member`.
NodePtr type_of_member_template_id(const Node& id, const Declaration& member, SymbolTable& st) {
    const Node* const declared = member.template_decl_node ? template_wrapped_decl(*member.template_decl_node) : nullptr;
    return declared && declared->kind == NodeKind::ClassDecl ? id_of_member_template(id, member)
                                                             : type_of_member_alias_id(id, member, st);
}

NodePtr type_named_by(const Declaration* member);

// Requests the bases of `cls` that have no instance yet: until they have, what `cls` inherits is not known.
bool request_missing_bases(const Declaration& cls, SymbolTable& st, int depth = 0) {
    if (depth > 16 || !cls.ast_node) return false;
    bool missing = false;
    const auto ask = [&](const Node& specifier) {
        if (specifier.kind != NodeKind::BaseSpec || specifier.children.empty() || !specifier.children[0]) return;
        const Declaration* const base = class_instance_for_type(*specifier.children[0], st, members_scope(&cls),
                                                                st.instance_registry());
        if (class_body(base)) {
            missing |= request_missing_bases(*base, st, depth + 1);
            return;
        }
        NodePtr id = deep_copy(*specifier.children[0]);
        reduce_inferred_alias_ids(id, st);
        missing |= id && id->kind == NodeKind::TemplateId && request_class_instance(*id, st);
    };
    for (const NodePtr& c : cls.ast_node->children) {
        if (!c) continue;
        ask(*c);
        if (c->kind == NodeKind::BaseSpecList)
            for (const NodePtr& b : c->children) if (b) ask(*b);
    }
    return missing;
}

// Do two bases of `struct D : A, B {}` have a member `name`, and not the same one ([class.member.lookup]/6)?
// Two types count, as in clang, if they are provably different. One-sided.
bool member_is_ambiguous(const Declaration& cls, const Node& name, SymbolTable& st) {
    struct Holder { const Declaration* cls; const std::vector<Declaration*>* members; };
    std::vector<Holder> holders;
    std::vector<const Declaration*> work{&cls};
    for (std::size_t i = 0; i < work.size(); ++i) {
        const Declaration* const c = work[i];
        const Scope* const members = i == 0 ? members_scope(c) : class_body(c);
        if (!members || i > 64) return false;
        const auto* const found = members->find_direct(name.text);
        if (found && !found->empty()) {
            holders.push_back({c, found});
            continue;
        }
        // `using J::type;` is the declaration of this class, and hides those of its bases (/4).
        if (using_declared_name(*c, name.text)) return false;
        for (const Declaration* const base : concrete_member_bases(c, st, st.instance_registry()))
            if (std::find(work.begin(), work.end(), base) == work.end()) work.push_back(base);
    }
    const auto is_type = [](const Declaration& d) { return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias; };
    const auto spelled = [&](const Declaration& d) {
        std::string text;
        NodePtr type = type_named_by(&d);
        reduce_inferred_alias_ids(type, st);
        const Node* const named = type ? peel_type_alias_chain(type.get(), st, d.owning_scope, st.instance_registry()) : nullptr;
        if (!named || tree_has_dependent_name_ref(*named) || named->kind == NodeKind::DecltypeExpr
            || !canonical::spell(*named, text, st.target_info()) || text.find("<expr>") != std::string::npos) text.clear();
        return text;
    };
    for (std::size_t i = 1; i < holders.size(); ++i) {
        const Holder& a = holders[0];
        const Holder& b = holders[i];
        if (*a.members == *b.members || derives_from(a.cls, b.cls, st) || derives_from(b.cls, a.cls, st)) continue;
        if (a.members->size() != 1 || b.members->size() != 1) continue;
        const Declaration& one = *a.members->front();
        const Declaration& other = *b.members->front();
        if (!is_type(one) && !is_type(other)) return true;
        if (!is_type(one) || !is_type(other)) continue;
        const std::string first = spelled(one), second = spelled(other);
        if (!first.empty() && !second.empty() && first != second) return true;
    }
    return false;
}

Named member_is_named(const Node& name, MemberWanted wanted, SymbolTable& st, const Scope* scope,
                      const Scope* from, NamedMember* named_member = nullptr, bool request = true) {
    const InstanceRegistry* const registry = st.instance_registry();
    // `P::template rebind<U>` is a template-id with a qualified head.
    if (name.kind == NodeKind::TemplateId && name.children.size() == 2 && name.children[0]
        && name.children[0]->kind == NodeKind::QualifiedName
        && !name.children[0]->children.empty() && !tree_has_dependent_name_ref(name)) {
        const NodePtr moved = deep_copy(*name.children[0]);
        auto id = std::make_unique<Node>();
        id->kind = NodeKind::TemplateId;
        id->resolved_decl = moved->children.back()->resolved_decl;
        id->replaces_template_param = moved->children.back()->replaces_template_param;
        id->children.push_back(std::move(moved->children.back()));
        id->children.push_back(deep_copy(*name.children[1]));
        moved->children.back() = std::move(id);
        return member_is_named(*moved, wanted, st, scope, from, named_member, request);
    }
    const std::size_t n = name.children.size();
    if (name.kind != NodeKind::QualifiedName || n < 2 || tree_has_dependent_name_ref(name))
        return Named::Undecided;
    bool known = true;
    if (const NodePtr bound = bound_to_global_scope(name, st, known))
        return member_is_named(*bound, wanted, st, scope, from, named_member, request);
    if (!known) return Named::Undecided;
    const bool type = wanted == MemberWanted::Type;
    Named answer = Named::Undecided;
    const Declaration* member = nullptr;   // what the components before name
    for (std::size_t i = 1; i < n; ++i) {
        // The type before `::`.
        NodePtr owned;
        const Node* prefix = name.children[0].get();
        if (i > 1) {
            owned = std::make_unique<Node>();
            owned->kind = NodeKind::QualifiedName;
            for (std::size_t k = 0; k < i; ++k)
                owned->children.push_back(deep_copy(*name.children[k]));
            if (member && !owned->children.back()->resolved_decl
                && owned->children.back()->kind == NodeKind::NameRef)
                owned->children.back()->resolved_decl = const_cast<Declaration*>(member);
            owned->resolved_decl = owned->children.back()->resolved_decl;
            // `C::template a<int>::m` of a member alias template: of the type that it stands for.
            if (NodePtr aliased = member ? type_of_member_alias_id(*name.children[i - 1], *member, st) : nullptr) {
                owned = std::move(aliased);
                member = nullptr;
            }
            prefix = owned.get();
        } else if (prefix && prefix->kind == NodeKind::TemplateId && !prefix->children.empty() && prefix->children[0]
                   && prefix->children[0]->kind == NodeKind::QualifiedName) {
            NamedMember head;
            const Named named = member_is_named(*prefix, MemberWanted::Type, st, scope, from, &head, request);
            if (named == Named::No || named == Named::Waiting) return named;
            owned = head.type ? type_of_member_alias_id(*prefix, *head.type, st) : nullptr;
            if (owned) prefix = owned.get();
        }
        while (prefix && prefix->kind == NodeKind::QualifiedType && !prefix->children.empty())
            prefix = prefix->children[0].get();
        const Node* const last = name.children[i].get();
        NodePtr denoted;
        if (prefix && prefix->kind == NodeKind::DecltypeExpr) {
            denoted = reduce_decltype_template_arg(*prefix, st, scope);
            prefix = denoted.get();
            while (prefix && prefix->kind == NodeKind::QualifiedType && !prefix->children.empty())
                prefix = prefix->children[0].get();
        }
        if (!prefix || !last) return Named::Undecided;
        const Node* peeled = peel_type_alias_chain(prefix, st, scope, registry);
        // `using I = decltype(v.begin());`, or `iterator_t<V>`: a member of the class that the expression has.
        for (int hop = 0; peeled && hop < 8; ++hop) {
            const bool expression = peeled->kind == NodeKind::DecltypeExpr;
            if (!expression && !(peeled->kind == NodeKind::TemplateId && template_id_names_alias_template(*peeled))) break;
            NodePtr named = expression ? reduce_decltype_template_arg(*peeled, st, scope)
                                       : try_reduce_alias_template_id(*peeled, st);
            if (!named && expression) return Named::Undecided;
            if (!named) break;
            denoted = std::move(named);
            prefix = denoted.get();
            while (prefix->kind == NodeKind::QualifiedType && !prefix->children.empty() && prefix->children[0])
                prefix = prefix->children[0].get();
            peeled = peel_type_alias_chain(prefix, st, scope, registry);
        }
        switch (peeled ? peeled->kind : prefix->kind) {
        case NodeKind::BuiltinType: case NodeKind::PointerType: case NodeKind::ReferenceType:
        case NodeKind::ArrayType: case NodeKind::FunctionType: case NodeKind::MemberPointerType:
            return Named::No;
        default:
            break;
        }
        // The members of an enumeration are its enumerators, and none of them is a type.
        if (const Node* const enumeration = semantics::enumeration_named(peeled ? *peeled : *prefix)) {
            if (type || i + 1 < n || last->kind != NodeKind::NameRef) return Named::No;
            bool defined = false;
            for (const NodePtr& c : enumeration->children) {
                if (!c || c->kind != NodeKind::Enumerator || c->children.empty() || !c->children[0]) continue;
                defined = true;
                if (c->children[0]->text == last->text) return Named::Yes;
            }
            return defined ? Named::No : Named::Undecided;
        }
        const Declaration* const pin = prefix->resolved_decl;
        if (pin && pin->kind == DeclKind::Namespace) continue;
        const Declaration* const cls = class_body(member) ? member
            : class_instance_for_type(*prefix, st, scope, registry);
        const Scope* const body = class_body(cls);
        if (!body) {
            for (const Node* t : {prefix, peeled})
                if (request && t && t->kind == NodeKind::TemplateId && request_class_instance(*t, st))
                    return Named::Waiting;
            return Named::Undecided;
        }
        const Node* leaf = last;
        if (leaf->kind == NodeKind::TemplateId && !leaf->children.empty())
            leaf = leaf->children[0].get();
        if (!leaf || leaf->kind != NodeKind::NameRef || leaf->text.empty()
            || leaf->text == cls->name) return Named::Undecided;
        const ClassMembers members = class_member_lookup(*cls, *leaf, st);
        const std::vector<Declaration*>* const hit = members.found;
        if (!hit) return !members.unknown ? Named::No : request && request_missing_bases(*cls, st) ? Named::Waiting : Named::Undecided;
        if (members.holder != cls && member_is_ambiguous(*cls, *leaf, st)) return Named::No;
        const bool must_be_type = type || i + 1 < n;
        answer = Named::Yes;
        const Declaration* found = nullptr;
        for (const Declaration* d : *hit)
            // (A made `t<int>` stands beside its template `t`.)
            if (d && (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias)
                && !(last->kind == NodeKind::TemplateId && found && found->template_decl_node)) found = d;
        if (named_member && i + 1 == n) *named_member = {found, members};
        const Named kind = members_are_wanted(*hit, must_be_type ? MemberWanted::Type : wanted,
                                              last->kind == NodeKind::TemplateId);
        if (kind != Named::Yes) return kind;
        if (!must_be_type) {
            if (from && wanted != MemberWanted::Any
                && std::all_of(hit->begin(), hit->end(), [&](const Declaration* d) {
                       return d && class_member_provably_inaccessible(*cls, members, *d, from); }))
                return Named::No;
            continue;
        }
        if (!last->replaces_template_param && class_member_provably_inaccessible(*cls, members, *found, from))
            return Named::No;
        member = found;
    }
    return answer;
}

// Makes the instances that the qualifiers of `name` are, or requests them where none may be made.
struct QualifyingClasses {
    bool made = false, missing = false;
};
void make_qualifying_classes(const Node& name, SymbolTable& st, const Scope* scope, QualifyingClasses& classes) {
    const InstanceRegistry* const registry = st.instance_registry();
    // `C::template t<int>` is a template-id with a qualified head.
    if (name.kind == NodeKind::TemplateId && !name.children.empty() && name.children[0])
        return make_qualifying_classes(*name.children[0], st, scope, classes);
    if (!registry || name.kind != NodeKind::QualifiedName) return;
    for (std::size_t i = 0; i + 1 < name.children.size(); ++i) {
        const Node* q = name.children[i].get();
        if (!q) continue;
        // `I::m` with `using I = V<int>::it;`: `it` is a member of the instance `V<int>`. With `using I = V<int>;` it is `I`.
        if (i == 0 && q->kind == NodeKind::NameRef) {
            const Node* const of = peel_type_alias_chain(q, st, scope, registry);
            if (of && of != q && of->kind == NodeKind::QualifiedName) make_qualifying_classes(*of, st, scope, classes);
            if (of && of->kind == NodeKind::TemplateId) q = of;
        }
        make_qualifying_classes(*q, st, scope, classes);
        if (q->kind != NodeKind::TemplateId || tree_has_dependent_name_ref(*q)
            || class_instance_for_type(*q, st, scope, registry)) continue;
        NodePtr cls = deep_copy(*q);
        reduce_inferred_alias_ids(cls, st);
        // `el<1, val<R>>` while `val<R>` stands for no type yet: the class for that name would be the primary template.
        if (!cls || cls->kind != NodeKind::TemplateId || pattern_holds_alias_template(*cls)) continue;
        if (class_instance_for_layout(*cls, st)) {
            classes.made = true;
        } else {
            classes.missing |= request_class_instance(*cls, st);
        }
    }
}
// `member_is_named`, which makes the classes it needs.
Named member_is_named_in_made_class(const Node& name, MemberWanted wanted, SymbolTable& st, const Scope* scope,
                                    const Scope* from, NamedMember* named_member) {
    Named named = member_is_named(name, wanted, st, scope, from, named_member);
    if (named == Named::Yes || named == Named::No) return named;
    QualifyingClasses classes;
    make_qualifying_classes(name, st, scope, classes);
    if (classes.made) named = member_is_named(name, wanted, st, scope, from, named_member);
    return named == Named::Undecided && classes.missing ? Named::Waiting : named;
}

const Node* peel_ref_cv(const Node* n) {
    while (n && (n->kind == NodeKind::QualifiedType || n->kind == NodeKind::ReferenceType) && !n->children.empty())
        n = n->children[0].get();
    return n;
}

// The type that a member names: what an alias stands for, or the class or enumeration itself.
NodePtr type_named_by(const Declaration* member) {
    if (!member || member->is_template || member->template_decl_node) return nullptr;
    if (const Node* const target = member->ast_node ? ast_helpers::alias_target_of(*member->ast_node) : nullptr)
        return tree_has_dependent_name_ref(*target) ? nullptr : deep_copy(*target);
    if (member->kind != DeclKind::Type) return nullptr;
    auto name = std::make_unique<Node>();
    name->kind = NodeKind::NameRef;
    name->text = member->name;
    name->resolved_decl = const_cast<Declaration*>(member);
    return name;
}

// The type of `decltype(a)`, also behind an alias: where that was the argument, `T()` is an object of the type.
NodePtr type_of_a_decltype(const Node& n, SymbolTable& st) {
    const Node* named = &n;
    const Scope* written_in = nullptr;
    for (int hops = 0; hops < 16 && named && named->kind == NodeKind::NameRef; ++hops) {
        const Declaration* const alias = named->resolved_decl;
        if (!alias || alias->is_template || !alias->ast_node) return nullptr;
        written_in = alias->owning_scope;
        named = ast_helpers::alias_target_of(*alias->ast_node);
    }
    return named && named->kind == NodeKind::DecltypeExpr ? reduce_decltype_template_arg(*named, st, written_in) : nullptr;
}

// `typename C::t(1)`, `typename C::t{}`: puts the type that `C::t` names there, and for `C::template t<int>`
// anywhere the id of the class template or what the alias stands for.
void name_constructed_types(Node& e, SymbolTable& st, const Scope* scope) {
    if (e.kind == NodeKind::RequiresExpr || e.kind == NodeKind::LambdaExpr) return;
    for (NodePtr& c : e.children) {
        if (!c) continue;
        if (e.kind != NodeKind::QualifiedName)
            if (NodePtr type = type_of_a_decltype(*c, st)) {
                c = std::move(type);
                continue;
            }
        name_constructed_types(*c, st, scope);
        const bool constructed = e.kind == NodeKind::CallExpr && &c == &e.children[0] && c->kind == NodeKind::QualifiedName;
        const Node* const head = c->kind == NodeKind::TemplateId && c->children.size() == 2 ? c->children[0].get() : nullptr;
        if (!constructed && (!head || head->kind != NodeKind::QualifiedName || head->resolved_decl
                             || head->children.empty() || head->children.back()->resolved_decl)) continue;
        NamedMember named;
        if (member_is_named_in_made_class(*c, MemberWanted::Any, st, scope, nullptr, &named) != Named::Yes
            || !named.type) continue;
        NodePtr type = constructed ? type_named_by(named.type) : type_of_member_template_id(*c, *named.type, st);
        if (type) c = std::move(type);
    }
}

// False: `base` is provably no base class of `cls`.
bool may_have_the_base(const Declaration& cls, const Declaration* base, SymbolTable& st, int depth = 0) {
    const auto bases = concrete_member_bases(&cls, st, st.instance_registry());
    if (!base || depth > 16 || bases.size() != semantics::base_specifier_facts(&cls).size()) return true;
    return std::any_of(bases.begin(), bases.end(), [&](const Declaration* b) {
        return !b || b == base || !b->introduced_scope || may_have_the_base(*b, base, st, depth + 1); });
}

// Where `C::m` or `object.m` stands in an expression.
enum class MemberUse { Value, Callee, Address };

// Is `e` a member that may not stand there: a type for a value, a non-static function that is
// neither called nor `&C::f` ([expr.prim.id.general]/3, [expr.ref]/7), a value of no class
// that is called ([expr.call]/1), an enumerator after `&`?
bool member_provably_misused(const Node& e, MemberUse use, SymbolTable& st, const Scope* scope, const Scope* from) {
    ClassMembers members;
    if (e.kind == NodeKind::QualifiedName || e.kind == NodeKind::TemplateId) {
        NamedMember named;
        const MemberWanted wanted = use != MemberUse::Callee ? MemberWanted::Value
                                  : stands_after_typename(e) ? MemberWanted::Type : MemberWanted::Any;
        if (member_is_named_in_made_class(e, wanted, st, scope, from, &named) == Named::No) return true;
        members = named.all;
    } else if (e.kind == NodeKind::MemberAccess && e.children.size() == 2 && e.children[0] && e.children[1]
               && !tree_has_dependent_name_ref(e)) {
        const bool arrow = e.punct_id == PunctuatorId::Arrow;
        const NodePtr type = arrow ? arrow_pointer_type(*e.children[0], st, scope)
                                   : infer_operand_type(*e.children[0], st, scope, st.instance_registry());
        const Node* const object = !type || !arrow ? type.get()
                                 : type->children.empty() ? nullptr : type->children[0].get();
        const Declaration* const cls = object ? class_for_access(*object, st, scope) : nullptr;
        const Node* name = e.children[1].get();
        if (name->kind == NodeKind::TemplateId && !name->children.empty()) name = name->children[0].get();
        if (!class_body(cls) || !name || name->kind != NodeKind::NameRef || name->text == cls->name) return false;
        members = class_member_lookup(*cls, *name, st);
    }
    if (!members.found || members.found->empty()) return false;
    const auto all_are = [&](auto&& is) {
        return std::all_of(members.found->begin(), members.found->end(), [&](const Declaration* d) { return d && is(*d); });
    };
    if (all_are([](const Declaration& d) { return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias; }))
        return use != MemberUse::Callee || e.kind == NodeKind::MemberAccess;
    const bool enumerator = all_are([](const Declaration& d) { return d.kind == DeclKind::Enumerator; });
    switch (use) {
    case MemberUse::Address:
        if (e.kind != NodeKind::MemberAccess) return enumerator;
        [[fallthrough]];
    case MemberUse::Value:
        return all_are([](const Declaration& d) { return d.kind == DeclKind::Function && !d.is_static_member; });
    case MemberUse::Callee: break;
    }
    if (enumerator) return true;
    // `C::f()` needs an object, which `this` may be in a class.
    if (e.kind != NodeKind::MemberAccess && all_are([](const Declaration& d) {
            return d.kind == DeclKind::Function && !d.is_static_member; })) {
        const Scope* const of = members.holder ? members_scope(members.holder) : nullptr;
        for (const Scope* s : {scope, from})
            for (; s; s = s->parent)
                if (s->kind == ScopeKind::Class && (s == of || !s->owning_decl
                                                    || may_have_the_base(*s->owning_decl, members.holder, st))) return false;
        return true;
    }
    if (!all_are([](const Declaration& d) { return d.kind == DeclKind::Variable; })) return false;
    NodePtr type = infer_operand_type(e, st, scope, st.instance_registry());
    if (!type) {
        Node pinned;
        pinned.kind = NodeKind::NameRef;
        pinned.text = members.found->front()->name;
        pinned.resolved_decl = members.found->front();
        type = infer_type(pinned, st, members.found->front()->owning_scope, st.instance_registry());
    }
    const Node* called = type ? peel_ref_cv(peel_type_alias_chain(peel_ref_cv(type.get()), st, scope, st.instance_registry()))
                              : nullptr;
    if (called && called->kind == NodeKind::PointerType && !called->children.empty() && called->children[0]) {
        const Node* const to = peel_type_alias_chain(called->children[0].get(), st, scope, st.instance_registry());
        called = to ? peel_ref_cv(to) : nullptr;
        return called && (called->kind == NodeKind::BuiltinType || called->kind == NodeKind::PointerType);
    }
    return called && ((called->kind == NodeKind::BuiltinType && called->keyword_id != KeywordId::Auto)
                      || called->kind == NodeKind::ArrayType || called->kind == NodeKind::MemberPointerType);
}

// The same for every member that the operands of the expression `e` name.
bool names_misused_member(const Node& e, MemberUse use, SymbolTable& st, const Scope* scope, const Scope* from) {
    const auto child = [&](std::size_t k, MemberUse as) {
        return k < e.children.size() && e.children[k] && names_misused_member(*e.children[k], as, st, scope, from);
    };
    std::size_t first = 0;
    MemberUse as = MemberUse::Value;
    switch (e.kind) {
    case NodeKind::QualifiedName: case NodeKind::TemplateId:
        return member_provably_misused(e, use, st, scope, from);
    case NodeKind::MemberAccess:
        return child(0, MemberUse::Value) || member_provably_misused(e, use, st, scope, from);
    case NodeKind::CallExpr:
        if (child(0, MemberUse::Callee)) return true;
        first = 1;
        break;
    case NodeKind::ParenExpr:
        if (use == MemberUse::Callee) as = use;
        break;
    case NodeKind::UnaryOp:
        if (e.punct_id == PunctuatorId::Amp) as = MemberUse::Address;
        break;
    case NodeKind::CastExpr: case NodeKind::NamedCast:
        first = 1;
        break;
    case NodeKind::PostfixUnaryOp: case NodeKind::BinaryOp: case NodeKind::TernaryExpr: case NodeKind::CommaExpr:
    case NodeKind::ArgList: case NodeKind::SubscriptExpr:
        break;
    default:
        return false;
    }
    for (std::size_t k = first; k < e.children.size(); ++k)
        if (child(k, as)) return true;
    return false;
}

// Does the expression `n` call a `C::f`?
bool calls_qualified_name(const Node& n) {
    if (n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::LambdaExpr) return false;
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
        && ast_helpers::peel_parens(n.children[0].get())->kind == NodeKind::QualifiedName) return true;
    return std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && calls_qualified_name(*c); });
}

// Does `n` name a member of a template parameter whose argument is no class
// (`V::b` with `int`)? Substitution fails there ([temp.deduct.general]/8).
bool names_member_of_scalar(const Node& n, const SubstitutionMap& mapping) {
    // There the missing member is the answer (`!requires { V::b; }`).
    if (n.kind == NodeKind::RequiresExpr) return false;
    if (n.kind == NodeKind::QualifiedName && n.children.size() >= 2 && n.children[0]) {
        const auto it = mapping.find(n.children[0]->text);
        const Node* arg = n.children[0]->kind != NodeKind::NameRef   // in the body of an instance
            ? ast_helpers::peel_cv(n.children[0].get())
            : it == mapping.end() ? nullptr : ast_helpers::peel_cv(it->second);
        if (arg && (arg->kind == NodeKind::PointerType || arg->kind == NodeKind::ReferenceType
                    || arg->kind == NodeKind::ArrayType || arg->kind == NodeKind::FunctionType
                    || arg->kind == NodeKind::MemberPointerType
                    || (arg->kind == NodeKind::BuiltinType
                        && arg->keyword_id != KeywordId::Auto
                        && arg->keyword_id != KeywordId::Decltype))) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && names_member_of_scalar(*c, mapping);
    });
}

bool names_missing_member(const Node& n, SymbolTable& st, const Scope* scope) {
    if (n.kind == NodeKind::RequiresExpr) return false;
    if (n.kind == NodeKind::QualifiedName)
        return names_no_member(n, MemberWanted::Any, st, scope);
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && names_missing_member(*c, st, scope);
    });
}

// Has a substitution made a name in `n` (the `B` of `B::type` for `typename T::type`)?
bool holds_substituted_name(const Node& n) {
    return n.replaces_template_param || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
        return c && holds_substituted_name(*c); });
}

}  // namespace

// See constraint.h.
void open_the_members_named_in(Node& n) {
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (!n.children[i]) continue;
        if (n.kind == NodeKind::QualifiedName && i > 0) n.children[i]->replaces_template_param = true;
        open_the_members_named_in(*n.children[i]);
    }
}

namespace {

// Is there a `T::m` in `n`, with a template parameter `T`?
bool names_member_of_parameter(const Node& n, const SubstitutionMap& mapping) {
    if (n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::LambdaExpr) return false;
    return (n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children[0] && n.children[0]->kind == NodeKind::NameRef
            && mapping.count(n.children[0]->text) != 0)
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_member_of_parameter(*c, mapping); });
}

// `same<typename T::type, int>`: an argument of the concept that names nothing makes the atoms
// where its parameter stands not satisfied ([temp.constr.atomic]/3), and those alone.
bool names_missing_argument(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                            SymbolTable& st, const Scope* scope) {
    const auto missing = [&](const Node* a) {
        const auto qualified = [](auto&& self, const Node& n) -> bool {   // or `common_type_t<A, B>`, which stands for one
            return n.kind == NodeKind::QualifiedName
                || (n.kind == NodeKind::TemplateId && template_id_names_alias_template(n))
                || std::any_of(n.children.begin(), n.children.end(),
                               [&](const NodePtr& c) { return c && self(self, *c); });
        };
        if (!a || !qualified(qualified, *a) || tree_has_dependent_name_ref(*a)) return false;
        // In a concept the one who names the concept needs the access. (Where an operand calls `f(x)`, this is not asked:
        // `f` is looked up from the concept.)
        const Scope* const judged = current_substitution_scope();
        const SubstitutionContext named_in(judged || has_decltype(*a) ? judged : concept_use_scope(scope, nullptr));
        if (!type_provably_ill_formed(*a, st, scope)) return false;
        // `U` deduced as the private class `P::Number` from the result of a function of `P`: the clause around `U` need
        // not have access to it. The `B::type` that `typename T::type` stands for is named here.
        if (holds_substituted_name(*a)) return true;
        const NodePtr given = deep_copy(*a);
        open_the_members_named_in(*given);
        return type_provably_ill_formed(*given, st, scope);
    };
    if (atom.kind == NodeKind::RequiresExpr || atom.kind == NodeKind::LambdaExpr) return false;
    if (atom.kind == NodeKind::NameRef) {
        if (const auto one = mapping.find(atom.text); one != mapping.end()) return missing(one->second);
        const auto many = packs.find(atom.text);
        return many != packs.end() && std::any_of(many->second.begin(), many->second.end(), missing);
    }
    return std::any_of(atom.children.begin(), atom.children.end(), [&](const NodePtr& c) {
        return c && names_missing_argument(*c, mapping, packs, st, scope); });
}

// `requires(A... a) {…}`
bool has_parameter_pack(const Node& re) {
    if (re.children.size() < 2 || !re.children[0] || re.children[0]->kind != NodeKind::ParenGroup
        || re.children[0]->children.empty() || !re.children[0]->children[0]) return false;
    const auto& params = re.children[0]->children[0]->children;
    return std::any_of(params.begin(), params.end(), [](const NodePtr& p) {
        return p && p->kind == NodeKind::ParamDecl
            && (p->is_pack || (!p->children.empty() && p->children[0] && p->children[0]->kind == NodeKind::PackExpansion)); });
}

ConstraintResult eval_requires_expr(const Node& re,
                                      const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st, const Scope* scope) {
    if (re.children.empty()) return {true, nullptr};
    if (has_parameter_pack(re)) {   // a parameter for each element, as `substitute` writes them
        SubstitutionResult expanded = substitute(re, {}, pack_mapping, st.target_info());
        if (expanded.ok && expanded.tree && !has_parameter_pack(*expanded.tree))
            return eval_requires_expr(*st.adopt_synth_node(std::move(expanded.tree)), mapping, pack_mapping, st, scope);
    }
    const Node& body = *re.children.back();
    if (body.kind != NodeKind::Block) return {true, nullptr, true};
    const long asked = class_requests_waited_for();

    // Synthesise a scope binding the requires-expr's parameters to
    // their substituted types. `infer_type` runs against this scope
    // when evaluating compound-requirement result-type checks. Null
    // when the requires-expr has no parameter list.
    Scope* inner_scope = one_parameter_scope(synthesise_req_param_scope(re, mapping, pack_mapping, st, scope), st);
    const Scope* eval_scope = inner_scope ? inner_scope : scope;
    // [expr.prim.req.general]/2: what the requirements name are unevaluated operands.
    const UnevaluatedOperandScope unevaluated(eval_scope);
    // A parameter whose type cannot be formed makes the expression false
    // ([expr.prim.req.general]/5): `T& a` with `T = void`. The type may name an
    // earlier parameter: `requires(T* p, decltype(*p) x)`.
    if (requires_parameter_provably_ill_formed(re, mapping, pack_mapping, st, eval_scope)) {
        return {false, &re};
    }
    // `const iter_difference_t<I> n` before that type is known: an operator chosen for `j - n` would be a guess.
    if (inner_scope && !semantics::in_final_fold())
        for (const auto& entry : inner_scope->by_name)
            for (Declaration* d : entry.second) {
                if (!d || !d->synthesized_type || has_decltype(*d->synthesized_type) || tree_has_dependent_name_ref(*d->synthesized_type)) continue;
                NodePtr type = deep_copy(*d->synthesized_type);
                const AliasReading reading = read_aliases(type, st);
                if (reading == AliasReading::Waits) return {true, nullptr, true};
                if (reading == AliasReading::Read) d->synthesized_type = std::move(type);
            }
    // #2240 — the scope the requires-expression is WRITTEN in (stamped by
    // build_scopes and carried by every copy), the context its access
    // checks belong to. Null for a synthetic requirement
    // (`expression_well_formed`): no access verdict is then given.
    const Scope* definition_scope = re.requires_definition_scope;
    // Its access checks belong there too, but those of a concept belong to the
    // declaration or expression that names the concept, as g++ and clang read
    // [temp.constr.atomic]/3: `C<D>` may use a private member in a member of `D`.
    const Scope* const access_scope = definition_scope && scope_of_a_concept(definition_scope)
        ? concept_use_scope(scope, definition_scope) : scope_in_instance(definition_scope, scope);

    // Recursive helper: peel through `QualifiedType` (cv) and
    // `ReferenceType` so a `T&&` receiver lands on the underlying
    // class-name node.

    // Walk a substituted simple-requirement expression and check
    // that each `recv.method(...)` / `recv.field` site resolves to
    // an actual member of the receiver's class. We don't model the
    // full SFINAE machinery — for shapes we can't introspect (free
    // calls, operator overloads, …) we stay permissive and
    // continue treating substitution-OK as the verdict, matching
    // the old default-true behaviour so we don't regress concepts
    // that previously evaluated through.
    // #1152 — set when the walker took a PERMISSIVE exit because it
    // could not see an operand (no type, a type name it cannot resolve
    // to a class): its `true` there is "not checked", and the whole
    // requires-expression is then UNDECIDED unless a requirement fails
    // outright. A permissive exit over a shape the walker DID see (a
    // builtin operand, a class with a member / hidden friend / visible
    // free operator) stays a decided `true` — that is this walker's
    // established one-sided rule, not an unknown operand.
    bool req_undecided = names_undeduced_variable(re);
    // #2976 — whether member `d` can be called on a CONST object
    // expression. [over.match.funcs]/4-5: the implicit object parameter
    // of a non-static member that is not `const`-qualified is `X&` /
    // `X&&`, which a const object cannot bind, so such a member is never
    // viable for `r.f()` with `const T& r` (nor `p->f()` with a pointer
    // to const). An explicit object parameter ([dcl.fct]/6) is a
    // parameter like any other and is not judged here; a shape this
    // predicate cannot read (no FuncDef/FuncDecl) stays callable.
    // #2976 — whether an object of type `t` is const, read through
    // reference collapsing: [dcl.ref]/1 ignores a cv-qualifier applied
    // to a reference type, so `const T&` with `T = A&` is `A&` (and
    // `const T` with `T = A&` is `A&` too). Only the cv of the
    // innermost referent counts; an alias there is read as before.
    auto object_type_is_const = [](const Node* t) -> bool {
        bool const_seen = false;
        while (t) {
            if (t->kind == NodeKind::ReferenceType) {
                const_seen = false;
                t = t->children.empty() ? nullptr : t->children[0].get();
                continue;
            }
            if (t->kind == NodeKind::QualifiedType) {
                if (t->keyword_id == KeywordId::Const) const_seen = true;
                t = t->children.empty() ? nullptr : t->children[0].get();
                continue;
            }
            break;
        }
        return const_seen || (t && value_category::is_const_qualified_type(t));
    };
    auto const_object_may_call = [](const Declaration* d) -> bool {
        if (!d || d->kind != DeclKind::Function || !d->ast_node) return true;
        const Node& fn = *d->ast_node;
        if (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) {
            return true;
        }
        return d->is_static_member || d->is_const_method
            || ast_helpers::has_explicit_object_parameter(fn);
    };
    // Asks for the specialisation `W<int>` that is the class of a parameter
    // named in `expr` and has no instance yet; true when one was asked for.
    std::function<bool(const Node&, bool)> request_parameter_classes;
    request_parameter_classes = [&](const Node& expr, bool nested) -> bool {
        bool waiting = false;
        if (expr.kind == NodeKind::NameRef) {
            for (const Scope* s = eval_scope; s && s->ast_node
                 && s->ast_node->kind == NodeKind::RequiresExpr; s = s->parent) {
                const auto* found = s->find_direct(expr.text);
                if (!found || found->size() != 1 || !found->front()
                    || !found->front()->synthesized_type) continue;
                const Node* type = peel_ref_cv(found->front()->synthesized_type.get());
                if (type && type->kind == NodeKind::PointerType && nested && !type->children.empty())
                    type = peel_ref_cv(type->children[0].get());
                if (type) type = peel_ref_cv(peel_type_alias_chain(type, st, eval_scope,
                                                                   st.instance_registry()));
                // `Holds<int>::iterator` is known when `Holds<int>` is made.
                if (type && type->kind == NodeKind::QualifiedName) return request_qualifying_classes(*type, st);
                return type && type->kind == NodeKind::TemplateId
                    && request_class_instance(*type, st);
            }
            return false;
        }
        for (const NodePtr& c : expr.children) {
            if (c && (nested || c->kind == NodeKind::NameRef || c->kind == NodeKind::ParenExpr))
                waiting |= request_parameter_classes(*c, nested);
        }
        return waiting;
    };
    // What an object of a class converts to, and what is converted to the class, is known when there is the class
    // ([temp.inst]/2): the operands of an assignment, a new-expression and a cast that are objects of a specialization
    // without an instance ask for it, and so do the arguments and parameters of a function called through a
    // pointer or a reference. Does `e` wait for one?
    const auto written_type = [&](const Node* t) {
        return t ? peel_ref_cv(peel_type_alias_chain(peel_ref_cv(t), st, eval_scope, st.instance_registry())) : nullptr;
    };
    const auto class_waits = [&](const Node* t) {
        const Node* const cls = written_type(t);
        return cls && cls->kind == NodeKind::TemplateId && !tree_has_dependent_name_ref(*cls)
            && request_class_instance(*cls, st);
    };
    std::function<bool(const Node&)> classes_of_operands_wait;
    classes_of_operands_wait = [&](const Node& e) {
        bool waits = false;
        for (const NodePtr& c : e.children) {
            if (!c) continue;
            if (c->kind == NodeKind::ArgList || c->kind == NodeKind::InitList || c->kind == NodeKind::ArrayType)
                waits |= classes_of_operands_wait(*c);
            else if (const NodePtr type = infer_operand_type(*c, st, eval_scope))
                waits |= class_waits(type.get());
        }
        return waits;
    };
    const auto operand_classes_wait = [&](const Node& e) {
        if (e.kind == NodeKind::NewExpr || (e.kind == NodeKind::BinaryOp && e.punct_id == PunctuatorId::Assign))
            return classes_of_operands_wait(e);
        if ((e.kind == NodeKind::CastExpr || (e.kind == NodeKind::NamedCast && e.keyword_id == KeywordId::StaticCast))
            && e.children.size() == 2 && e.children[0] && e.children[1]) {
            const NodePtr from = infer_operand_type(*e.children[1], st, eval_scope);
            const bool target_waits = class_waits(e.children[0].get());
            return class_waits(from.get()) || target_waits;
        }
        if (e.kind != NodeKind::CallExpr || e.children.empty() || !e.children[0]) return false;
        const NodePtr callee = [&] {
            const ExceptionSpecsNotAsked parameters_alone;
            return infer_operand_type(*e.children[0], st, eval_scope);
        }();
        const Node* fn = written_type(callee.get());
        const bool pointer = fn && fn->kind == NodeKind::PointerType && !fn->children.empty();
        if (pointer) fn = written_type(fn->children[0].get());
        if (!fn || fn->kind != NodeKind::FunctionType || fn->children.size() < 2 || !fn->children[1]
            || (!pointer && ast_helpers::peel_parens(e.children[0].get())->kind == NodeKind::NameRef)) return false;
        bool waits = classes_of_operands_wait(e);
        for (const NodePtr& p : fn->children[1]->children)
            if (p && p->kind == NodeKind::ParamDecl && !p->children.empty()) waits |= class_waits(p->children[0].get());
        return waits;
    };
    // The scope with the members of an object of type `type`. A specialization of a class template
    // does not have those of the primary template: the instance is asked, and there is no answer
    // (null) before it is made.
    const auto members_of_object = [&](const Node& type) -> const Scope* {
        const Node* named = &type;
        if (type.kind == NodeKind::TemplateId && !type.children.empty() && type.children[0]) {
            if (const Scope* const own =
                    class_body(class_instance_for_type(type, st, eval_scope, st.instance_registry()))) return own;
            named = type.children[0].get();
        }
        if (named->kind != NodeKind::NameRef && named->kind != NodeKind::QualifiedName) return nullptr;
        const Declaration* const cls = resolve_class_decl_for_concept(*named, st, eval_scope);
        if (!cls || cls->kind != DeclKind::Type || !cls->introduced_scope) return nullptr;
        if (named != &type && !st.specializations_of(cls).empty()) {
            if (request_class_instance(type, st)) req_undecided = true;
            return nullptr;
        }
        const Scope* const body = cls->introduced_scope;
        if (body->kind == ScopeKind::TemplateParams)
            for (const Scope* const c : body->children)
                if (c && c->kind == ScopeKind::Class) return c;
        return body->kind == ScopeKind::Class ? body : nullptr;   // an alias template has no members
    };
    // `template <class U> operator U();` is what `x.operator int()` may name.
    const auto has_conversion_template = [&](const Declaration& cls) {
        std::vector<const Declaration*> classes{&cls};
        for (std::size_t i = 0; i < classes.size() && i < 64; ++i) {
            if (const Scope* const body = class_body(classes[i]))
                for (const auto& [name, declared] : body->by_name)
                    if (name.rfind("operator ", 0) == 0
                        && std::any_of(declared.begin(), declared.end(), [](const Declaration* d) {
                               return d && d->is_template; })) return true;
            for (const Declaration* const b : concrete_member_bases(classes[i], st, st.instance_registry()))
                if (b) classes.push_back(b);
        }
        return false;
    };
    // A member the class itself does not declare: no base has it, as far as they are known.
    const auto no_base_has_member = [&](const Scope* member_scope, const Node& name) {
        if (member_scope->owning_decl && name.kind == NodeKind::NameRef && name.text.rfind("operator ", 0) == 0
            && has_conversion_template(*member_scope->owning_decl)) return false;
        if (!bases_may_hide_member(member_scope)) return true;
        const Declaration& cls = *member_scope->owning_decl;
        if (cls.is_template) return false;
        const ClassMembers members = class_member_lookup(cls, name, st);
        // The class was made a moment ago, and what its base `B<T>` names is not known yet.
        if (!members.found && members.unknown) req_undecided = true;
        return !members.found && !members.unknown;
    };
    std::function<bool(const Node&)> well_formed;
    well_formed = [&](const Node& e) -> bool {
        // The body of a lambda is no part of the expression ([temp.deduct.general]/9), its declaration is; a parameter
        // `auto& s` has no type before the call.
        if (e.kind == NodeKind::LambdaExpr) {
            const bool undecided = req_undecided;
            const bool formed = std::all_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) {
                return !c || c->kind == NodeKind::Block || well_formed(*c); });
            if (semantics::is_generic_lambda(e)) req_undecided = undecided;   // what depends on its own parameters is asked at the call
            return formed;
        }
        // `T1<V>{}`, `T1<V>::f()` where the constraints of `T1` refuse `V`.
        if (e.kind == NodeKind::TemplateId
            && (class_constraints_fail(e, st, eval_scope) || unconverted_template_argument(e, st, eval_scope))) return false;
        // `t.~T()` calls the destructor of a class, and none for a scalar ([expr.prim.id.dtor]).
        if (e.kind == NodeKind::CallExpr && !e.children.empty() && e.children[0]
            && e.children[0]->is_destructor_name && !e.children[0]->children.empty()
            && e.children[0]->children[0]) {
            if (!well_formed(*e.children[0]->children[0])) return false;
            // The type after `~` is no reference ([expr.prim.id.dtor]/2). A template parameter stands
            // there under its own name.
            const Node* named = e.children[0]->children.size() > 1 ? e.children[0]->children[1].get() : nullptr;
            if (named && named->kind == NodeKind::NameRef) {
                const auto argument = mapping.find(named->text);
                if (argument != mapping.end() && argument->second) named = argument->second;
            }
            if (named) named = peel_type_alias_chain(named, st, eval_scope, st.instance_registry());
            if (named && named->kind == NodeKind::ReferenceType) return false;
            const NodePtr type = destroyed_type(*e.children[0], st, eval_scope);
            if (!type) {
                req_undecided = true;
                return true;
            }
            if (type->kind == NodeKind::ArrayType || type->kind == NodeKind::FunctionType) return false;
            const std::optional<bool> callable = semantics::destructor_callable(*type, st, eval_scope, false);
            if (!callable && type_is_only_declared(*type, st, eval_scope)) return false;
            if (!callable) {
                if (type->kind == NodeKind::TemplateId) request_class_instance(*type, st);
                req_undecided = true;
            }
            // From inside a class a destructor that is not public may be accessible.
            bool in_class = false;
            for (const Scope* c = access_scope; c && !in_class; c = c->parent) in_class = c->kind == ScopeKind::Class;
            return callable != false || in_class;
        }
        if ((e.kind == NodeKind::CallExpr || e.kind == NodeKind::QualifiedName)
            && !e.children.empty() && e.children[0]
            && (e.children[0]->kind == NodeKind::TemplateId
                || e.children[0]->kind == NodeKind::QualifiedName)
            && !well_formed(*e.children[0])) return false;
        // `make<it<T>&>()` with a template argument that is no type.
        if (e.kind == NodeKind::TemplateId && !tree_has_dependent_name_ref(e)
            && type_provably_ill_formed(e, st, eval_scope)) return false;
        // An operator of a class is looked for in the complete class.
        if ((e.kind == NodeKind::UnaryOp || e.kind == NodeKind::PostfixUnaryOp
             || e.kind == NodeKind::BinaryOp || e.kind == NodeKind::SubscriptExpr)
            && request_parameter_classes(e, /*nested=*/false)) req_undecided = true;
        if (e.kind == NodeKind::CallExpr && !e.children.empty() && e.children[0]
            && waits_for_class_of_variable(*e.children[0], st, eval_scope)) req_undecided = true;
        if (const_builtin_mutation_target(e, st, eval_scope)
            || assignment_provably_deleted(e, st, eval_scope, access_scope)
            || expression_provably_selects_deleted(e, st, eval_scope, access_scope)
            || choose_operator(e, st, eval_scope, definition_scope ? &e : nullptr).ill_formed) return false;
        // [expr.sizeof]/1, [expr.alignof]/1: no incomplete type.
        if ((e.kind == NodeKind::SizeofExpr || e.kind == NodeKind::SizeofType)
            && e.children.size() == 1 && e.children[0]
            && !tree_has_dependent_name_ref(*e.children[0])) {
            if (type_provably_ill_formed(*e.children[0], st, eval_scope)) return false;
            const NodePtr expression_type = infer_type(*e.children[0], st, eval_scope);
            const Node* type = expression_type ? expression_type.get() : e.children[0].get();
            const NodePtr denoted = type->kind == NodeKind::DecltypeExpr
                ? infer_decltype_type(*type, st, eval_scope, st.instance_registry()) : nullptr;
            if (denoted) type = denoted.get();
            if (type->kind == NodeKind::ReferenceType && !type->children.empty())
                type = type->children[0].get();
            const Node* array = peel_type_alias_chain(type, st, eval_scope,
                                                      st.instance_registry());
            if (e.keyword_id != KeywordId::Alignof && array && array->kind == NodeKind::ArrayType
                && (array->children.size() < 2 || !array->children[1])) return false;
            // A specialisation of a class template that is only declared.
            if (array && array->kind == NodeKind::TemplateId && !array->children.empty()
                && array->children[0]) {
                const Node* head = array->children[0].get();
                if (!head->resolved_decl && head->kind == NodeKind::QualifiedName
                    && !head->children.empty() && head->children.back())
                    head = head->children.back().get();
                const Declaration* primary = head->resolved_decl;
                const Node* cls = primary && primary->is_template ? primary->ast_node.get() : nullptr;
                if (cls && cls->kind == NodeKind::ClassDecl
                    && std::none_of(cls->children.begin(), cls->children.end(),
                           [](const NodePtr& c) { return c && c->kind == NodeKind::ClassBody; })
                    && st.specializations_of(primary).empty()) return false;
            }
            if (type_has_no_size(*type, st, eval_scope)) return false;
            semantics::AstLayoutRefusal refusal;
            if (e.keyword_id == KeywordId::Alignof)
                semantics::ast_alignof(*type, st, eval_scope, &refusal);
            else
                semantics::ast_sizeof(*type, st, eval_scope, &refusal);
            if (refusal.kind == semantics::AstLayoutRefusal::Incomplete) return false;
        }
        // `recv.method(args...)` member-call shape — verify some
        // overload of `method` matches the call's arg count. Without
        // this, a `requires { a.allocate(n, hint); }` clause matching
        // a class that only has a 1-arg `allocate(n)` fires positive
        // because the bare member-name check below only confirms the
        // name exists. Arity is the cheapest signal that
        // distinguishes member-detection probes by signature shape.
        if (e.kind == NodeKind::CallExpr
            && e.children.size() == 2
            && e.children[0]
            && e.children[0]->kind == NodeKind::MemberAccess
            && e.children[0]->children.size() == 2
            && e.children[0]->children[1]
            && e.children[0]->children[1]->kind == NodeKind::NameRef
            && e.children[1]
            && e.children[1]->kind == NodeKind::ArgList) {
            const Node& mem = *e.children[0];
            const Node& method_ref = *mem.children[1];
            NodePtr recv_ty =
                infer_operand_type(*mem.children[0], st, eval_scope);
            if (!recv_ty
                && mem.children[0]->kind == NodeKind::NamedCast
                && !mem.children[0]->children.empty()
                && mem.children[0]->children[0]) {
                recv_ty = deep_copy(*mem.children[0]->children[0]);
            }
            if (recv_ty && mem.punct_id == PunctuatorId::Arrow) {
                const Node* const pointer = peel_ref_cv(recv_ty.get());
                if (pointer && pointer->kind != NodeKind::PointerType) {
                    recv_ty = arrow_pointer_type(*mem.children[0], st, eval_scope);
                }
            }
            if (recv_ty) {
                const Node* base = peel_ref_cv(recv_ty.get());
                if (mem.punct_id == PunctuatorId::Arrow
                    && base && base->kind == NodeKind::PointerType
                    && !base->children.empty()) {
                    base = peel_ref_cv(base->children[0].get());
                }
                if (base) {
                    if (const Scope* const member_scope = members_of_object(*base)) {
                        const auto* hit =
                            member_scope->find_direct(conversion_function_member_key(
                                member_scope, method_ref, st.target_info()));
                        if (!hit || hit->empty()) {
                            if (no_base_has_member(member_scope, method_ref)) {
                                return false;
                            }
                            // The clause of a member of `B<D>` is known when that base is made.
                            if (request_associated_classes(*base, st, eval_scope)) {
                                req_undecided = true;
                                return true;
                            }
                        } else {
                        const int written_args =
                            static_cast<int>(e.children[1]->children.size());
                        // #2976 — a non-const member is not viable on a
                        // const object (`const_object_may_call`).
                        const Node* object_t = recv_ty.get();
                        if (mem.punct_id == PunctuatorId::Arrow) {
                            const Node* p = peel_ref_cv(recv_ty.get());
                            object_t = p && p->kind == NodeKind::PointerType
                                           && !p->children.empty()
                                       ? p->children[0].get()
                                       : nullptr;
                        }
                        const bool recv_const = object_type_is_const(object_t);
                        bool any_match = false;
                        for (const Declaration* d : *hit) {
                            if (d->kind != DeclKind::Function) continue;
                            if (!d->ast_node) continue;
                            const Node& fn = *d->ast_node;
                            if (fn.kind != NodeKind::FuncDef
                                && fn.kind != NodeKind::FuncDecl) continue;
                            if (recv_const && !const_object_may_call(d)) continue;
                            if (fn.children.size() < 3) continue;
                            const Node& pl = *fn.children[2];
                            if (pl.kind != NodeKind::ParamList) continue;
                            // The object is the argument of an explicit object parameter.
                            const int n_args = written_args
                                + (ast_helpers::has_explicit_object_parameter(fn) ? 1 : 0);
                            int pc = 0;
                            int pc_min = 0;
                            bool variadic = false, ellipsis = false;
                            for (const auto& p : pl.children) {
                                if (!p) continue;
                                ellipsis |= p->kind == NodeKind::VariadicEllipsis;
                                if (p->kind == NodeKind::ParamDecl) {
                                    if (p->is_pack) variadic = true;
                                    ++pc;
                                    const bool has_default =
                                        p->children.size() >= 3;
                                    if (!has_default) pc_min = pc;
                                }
                            }
                            if (variadic) {
                                if (n_args >= pc - 1) {
                                    any_match = true;
                                    break;
                                }
                            } else if (n_args >= pc_min && (n_args <= pc || ellipsis)) {
                                any_match = true;
                                break;
                            }
                        }
                        const bool names_data_member =
                            std::all_of(hit->begin(), hit->end(), [](const Declaration* d) {
                                return d && d->kind == DeclKind::Variable;
                            });
                        // A call of an object is judged below as one that no member names.
                        if (!names_data_member && !any_match) return false;
                        if (names_data_member && base->kind == NodeKind::TemplateId
                            && !class_instance_for_type(*base, st, eval_scope, st.instance_registry())
                            && request_class_instance(*base, st)) req_undecided = true;
                        }
                    }
                }
            }
        }
        if (operand_classes_wait(e)) {
            req_undecided = true;
            return true;
        }
        // #2150 — a QUALIFIED call by name whose whole candidate set is
        // provably not viable is ill-formed, not "untyped": the one
        // decided answer of the overload ranker
        // (`call_provably_has_no_viable_candidate`, overload_proofs.cpp).
        // #2790 — an UNQUALIFIED call too, its ordinary lookup run from
        // the requirement's definition scope (null for a synthetic
        // requirement: then qualified calls only), and a call through
        // an object whose type supplies nothing to call (`f(1)` on a
        // class without `operator()`, on an `int`). Every other call
        // keeps the permissive default.
        bool waits = false;
        if (e.kind == NodeKind::CallExpr && e.children.size() == 2
            && e.children[0]
            && (call_provably_has_no_viable_candidate(
                    st, e, const_cast<Scope*>(eval_scope), lookup_scope_of_call(e, definition_scope, scope), &waits)
                || object_call_provably_ill_formed(st, e, eval_scope))) {
            return false;
        }
        req_undecided |= waits;
        if (e.kind == NodeKind::CallExpr
            && call_braced_initialization_error(st, e,
                                                const_cast<Scope*>(eval_scope))) {
            return false;
        }
        if (e.kind == NodeKind::CallExpr
            && construction_provably_ill_formed(st, e, eval_scope)) {
            return false;
        }
        // #3068 — `static_cast<const char*>(v)` from a class with no
        // conversion function: no direct-initialisation can exist.
        if (e.kind == NodeKind::NamedCast
            && static_cast_provably_ill_formed(st, e, eval_scope)) {
            return false;
        }
        // #2235 — more explicit template arguments than any candidate
        // takes: a substitution failure, qualified or not.
        if (e.kind == NodeKind::CallExpr
            && call_has_excess_explicit_template_args(
                   st, e, const_cast<Scope*>(eval_scope))) {
            return false;
        }
        // Recurse children first; if any sub-expression is
        // ill-formed the whole is ill-formed.
        for (const auto& c : e.children) {
            if (c && !well_formed(*c)) return false;
        }
        // Member-access shape: `recv.field` (or `recv->field`).
        // #734 — a built-in-spelled BINARY OPERATOR on a class operand
        // (`a * n`, `a + b`). Overload resolution would look for a
        // member `operator*` on the left operand's class, a free
        // `operator*` by unqualified lookup and ADL, or a conversion
        // of the class operand to something the built-in operator
        // takes. The requirement is PROVABLY unsatisfied when none of
        // those can exist: the operand's class is concrete (no bases
        // that could inherit one), declares no member operator of that
        // name and no conversion function, and no function of that
        // name is declared anywhere on the scope chains lookup / ADL
        // would search. Anything else — a template class, a base, a
        // free operator somewhere, an operand we cannot type — keeps
        // the permissive default. Arithmetic / bitwise / shift only:
        // comparisons have rewritten candidates and assignment is
        // always available for a class; shifts are left out with them
        // (`os << x` streams are the classic ADL case).
        // #2509 — `-e` / `~e` / `+e` over a SCOPED enumeration:
        // it has no contextual conversion to `bool` ([conv.bool]) and no
        // integral promotion ([conv.prom]/4 covers unscoped ones only), so
        // no built-in `!` / `-` / `~` / `+` takes it ([expr.unary.op]/7-10)
        // and the expression is ill-formed unless a user `operator<op>`
        // could take it. Which ones could is asked of the operator
        // resolution's own candidate assembly (overload.h
        // `operator_candidates`: unqualified lookup and ADL, hidden friends
        // of an enclosing class included); a candidate it cannot prove
        // non-viable, or a set it cannot know, keeps the permissive
        // default.
        // `!` asks the ONE `!` predicate (deduce.h `logical_not_verdict`):
        // it also proves a class with no conversion function ill-formed.
        if (e.kind == NodeKind::UnaryOp && e.children.size() == 1
            && e.children[0] && e.punct_id == PunctuatorId::LogicalNot
            && !e.resolved_decl) {
            NodePtr ot = infer_operand_type(*e.children[0], st, eval_scope);
            // #2537 (f15) — the operator's unqualified lookup is made
            // at the requirement's definition, ADL at instantiation.
            if (ot && logical_not_verdict(ot.get(), *e.children[0], e, st,
                                          eval_scope, nullptr,
                                          definition_scope ? &e : nullptr)
                          == LogicalNotVerdict::IllFormed)
                return false;
        }
        if (assignment_provably_ill_formed(st, e, eval_scope)
            && !assigns_by_a_member_open_to(e, st, eval_scope, access_scope)) return false;
        waits = false;
        if (operands_provably_refused(e, st, eval_scope, access_scope, definition_scope ? &e : nullptr, waits)) return false;
        req_undecided |= waits;
        if (e.kind == NodeKind::BinaryOp && e.children.size() == 2
            && e.children[0] && e.children[1]) {
            static const PunctuatorId kProbed[] = {
                PunctuatorId::Plus,    PunctuatorId::Minus,
                PunctuatorId::Star,    PunctuatorId::Slash,
                PunctuatorId::Percent, PunctuatorId::Amp,
                PunctuatorId::Pipe,    PunctuatorId::Caret,
            };
            // H2 (ledger row: `requires { a == a; }` satisfied for a
            // class with no `operator==`) — the comparisons too. Their
            // REWRITTEN candidates ([over.match.oper]/3.4) are named:
            // `x != y` also finds `operator==`, `x < y` (and `>`, `<=`,
            // `>=`) also `operator<=>`, both in either operand order,
            // so the probe asks every one of those names and counts a
            // member of EITHER operand's class.
            static const PunctuatorId kCompared[] = {
                PunctuatorId::Equal, PunctuatorId::NotEqual,
                PunctuatorId::Less,       PunctuatorId::Greater,
                PunctuatorId::LessEqual,  PunctuatorId::GreaterEqual,
                PunctuatorId::Spaceship,
            };
            bool probed = false;
            for (PunctuatorId pid : kProbed) probed = probed || pid == e.punct_id;
            bool is_cmp = false;
            for (PunctuatorId pid : kCompared) is_cmp = is_cmp || pid == e.punct_id;
            probed = probed || is_cmp;
            if (probed) {
                std::string key =
                    "operator" + std::string(punct_spelling(e.punct_id));
                std::vector<std::string> keys{key};
                if (e.punct_id == PunctuatorId::NotEqual) {
                    keys.push_back("operator==");
                } else if (is_cmp && e.punct_id != PunctuatorId::Equal
                           && e.punct_id != PunctuatorId::Spaceship) {
                    keys.push_back("operator<=>");
                }
                // Wave d10 F8 — a constructor TEMPLATE `template<class E,
                // class = enable_if_t<COND>> C(E e)` (or one constrained
                // by a `requires` clause) is no converting constructor
                // from `cls` when, with `E` = `cls`, COND / the
                // constraints are DECIDED false: the substitution fails
                // ([temp.deduct]/8) or the constraints are not satisfied
                // ([over.match.viable]/3), and the template is no
                // candidate. Without it `std::error_code`'s
                // `template<class ErrorCodeEnum, class =
                // enable_if_t<is_error_code_enum_v<ErrorCodeEnum>>>
                // error_code(ErrorCodeEnum)` made every class reach
                // `operator<=>(const error_code&, const error_code&)`
                // inside namespace std. Any other shape — another
                // first parameter, an undecided condition — keeps the
                // permissive answer.
                // Set below, once the operands are typed: no operand's type
                // carries `volatile` (both typed).
                bool operands_volatile_free = false;
                auto ctor_template_refuses = [&](const Declaration& c,
                                                 const Declaration* cls) {
                    const Node* td = c.template_decl_node;
                    if (!cls || !c.ast_node || !td
                        || td->kind != NodeKind::TemplateDecl
                        || td->children.empty() || !td->children[0]
                        || td->children[0]->kind != NodeKind::TemplateParamList) {
                        return false;
                    }
                    const Node* pl = nullptr;
                    for (const auto& ch : c.ast_node->children) {
                        if (ch && ch->kind == NodeKind::ParamList) {
                            pl = ch.get();
                            break;
                        }
                    }
                    if (!pl || pl->children.empty() || !pl->children[0]
                        || pl->children[0]->kind != NodeKind::ParamDecl
                        || pl->children[0]->children.empty()) {
                        return false;
                    }
                    // `E` is substituted by what [temp.deduct.call] deduces
                    // from the operand, and only where that is `cls` for
                    // every operand this probe can be handed:
                    //  - a NON-reference `E` (any top-level cv): /2 drops
                    //    the operand's top-level cv and reads no value
                    //    category, so `E` = `cls`;
                    //  - an lvalue reference to CONST `E` (`const E&`):
                    //    /3 deduces `const E` against the operand's cv
                    //    type, so `E` = `cls` unless the operand is
                    //    volatile (`volatile cls`) — refused only when no
                    //    operand's type carries `volatile`.
                    // Every other reference — `E&` (`E` = `const cls` for a
                    // const operand), a forwarding `E&&` (`E` = `cls&` /
                    // `const cls&` for an lvalue), `const E&&` — deduces
                    // from the operand's cv and value category, which this
                    // probe does not read, so it keeps the permissive
                    // answer (RV-H f8a / f8e / f8f: an `enable_if_t<
                    // is_lvalue_reference_v<U>>` on `E(U&&)` was refused
                    // with `U` = `cls`).
                    const Node* p0 = pl->children[0]->children[0].get();
                    if (p0 && p0->kind == NodeKind::ReferenceType) {
                        if (p0->punct_id != PunctuatorId::Amp
                            || p0->children.empty() || !operands_volatile_free) {
                            return false;
                        }
                        p0 = p0->children[0].get();
                        bool is_const = false;
                        while (p0 && p0->kind == NodeKind::QualifiedType
                               && !p0->children.empty()) {
                            if (p0->keyword_id == KeywordId::Const) is_const = true;
                            p0 = p0->children[0].get();
                        }
                        if (!is_const) return false;
                    }
                    while (p0 && p0->kind == NodeKind::QualifiedType
                           && !p0->children.empty()) {
                        p0 = p0->children[0].get();
                    }
                    if (!p0 || p0->kind != NodeKind::NameRef) return false;
                    // `E`: the template type parameter the first
                    // function parameter names.
                    bool names_tparam = false;
                    for (const auto& tp : td->children[0]->children) {
                        if (tp && tp->kind == NodeKind::TemplateTypeParam
                            && !tp->is_pack && !tp->children.empty()
                            && tp->children[0]
                            && tp->children[0]->kind == NodeKind::NameRef
                            && tp->children[0]->text == p0->text) {
                            names_tparam = true;
                        }
                    }
                    if (!names_tparam) return false;
                    auto cls_ref = std::make_unique<Node>();
                    cls_ref->kind = NodeKind::NameRef;
                    cls_ref->text = cls->name;
                    cls_ref->resolved_decl = const_cast<Declaration*>(cls);
                    SubstitutionMap mapping;
                    mapping[p0->text] = cls_ref.get();
                    const Scope* cs = c.owning_scope;
                    auto decided_false = [](const ConstraintResult& r) {
                        return !r.satisfied && !r.undecided;
                    };
                    // Only `E` is mapped. A condition that also names
                    // ANOTHER template parameter of the constructor
                    // template (defaulted or not, type or non-type: `class
                    // V = long` decided by its default, or deduced from a
                    // later parameter) would read that name unsubstituted —
                    // found by ordinary lookup as whatever else it names
                    // (a namespace-scope `struct V`, RV-H r5e) — so such a
                    // condition is not evaluated and keeps the permissive
                    // answer. A name collected that is not a parameter
                    // only widens that.
                    std::vector<std::string_view> other_tparams;
                    for (const auto& tp : td->children[0]->children) {
                        if (!tp) continue;
                        for (const auto& ch : tp->children) {
                            if (ch && ch->kind == NodeKind::NameRef
                                && ch->text != p0->text) {
                                other_tparams.push_back(ch->text);
                            }
                            if (tp->kind == NodeKind::TemplateTypeParam) break;
                        }
                    }
                    auto names_other_tparam = [&](const Node* n, auto& self) -> bool {
                        if (!n) return false;
                        if (n->kind == NodeKind::NameRef) {
                            for (std::string_view nm : other_tparams) {
                                if (n->text == nm) return true;
                            }
                        }
                        for (const auto& ch : n->children) {
                            if (self(ch.get(), self)) return true;
                        }
                        return false;
                    };
                    const AssociatedConstraints ac = c.associated_constraints();
                    if (!names_other_tparam(ac.head, names_other_tparam)
                        && !names_other_tparam(ac.trailing, names_other_tparam)
                        && decided_false(evaluate_associated_constraints(
                               ac, mapping, {}, st, cs))) {
                        return true;
                    }
                    // An unnamed defaulted `class = enable_if_t<COND>`,
                    // also as the alias is found peeled in place later in
                    // the pipeline: `enable_if<COND>::type`.
                    auto enable_if_cond = [](const Node* def) -> const Node* {
                        auto leaf_is = [](const Node* n, std::string_view name) {
                            if (n && n->kind == NodeKind::QualifiedName
                                && !n->children.empty()) {
                                n = n->children.back().get();
                            }
                            return n && n->kind == NodeKind::NameRef
                                && n->text == name;
                        };
                        auto first_arg = [](const Node* tid) -> const Node* {
                            if (!tid || tid->kind != NodeKind::TemplateId
                                || tid->children.size() < 2 || !tid->children[1]
                                || tid->children[1]->children.empty()) {
                                return nullptr;
                            }
                            return tid->children[1]->children[0].get();
                        };
                        if (!def) return nullptr;
                        if (def->kind == NodeKind::TemplateId
                            && !def->children.empty()
                            && leaf_is(def->children[0].get(), "enable_if_t")
                            && def->children[1]
                            && def->children[1]->children.size() == 1) {
                            return first_arg(def);
                        }
                        if (def->kind == NodeKind::QualifiedName
                            && def->children.size() >= 2
                            && leaf_is(def->children.back().get(), "type")) {
                            const Node* tid =
                                def->children[def->children.size() - 2].get();
                            if (tid && tid->kind == NodeKind::TemplateId
                                && !tid->children.empty()
                                && leaf_is(tid->children[0].get(), "enable_if")) {
                                return first_arg(tid);
                            }
                        }
                        return nullptr;
                    };
                    for (const auto& tp : td->children[0]->children) {
                        if (!tp || tp->kind != NodeKind::TemplateTypeParam
                            || tp->children.empty() || !tp->children.back()) {
                            continue;
                        }
                        const Node* cond = enable_if_cond(tp->children.back().get());
                        if (cond && !names_other_tparam(cond, names_other_tparam)
                            && decided_false(evaluate_constraint(
                                        *cond, mapping, {}, st, cs))) {
                            return true;
                        }
                    }
                    return false;
                };
                // Could this parameter type take an object of class
                // `cls`? Yes for `cls` itself, for anything we cannot
                // resolve, for templates, and for a concrete class
                // whose constructors might take `cls` (one user-defined
                // conversion). No for builtins, pointers and arrays —
                // `cls` has no conversion function (checked by the
                // caller), so nothing of its could reach them.
                // #3027 — `closure`, when given, is `cls` and every base
                // of it (`resolution_proves_none` below): a parameter of
                // any of those classes takes `cls` (derived-to-base), as
                // does a constructor from one.
                auto param_may_take = [&](const Node* pt,
                                          const Declaration* cls,
                                          const std::vector<const Declaration*>*
                                              closure = nullptr) -> bool {
                    auto is_cls = [&](const Declaration* x) {
                        return x == cls
                            || (closure
                                && std::find(closure->begin(), closure->end(), x)
                                       != closure->end());
                    };
                    const Node* b = peel_ref_cv(pt);
                    if (!b) return true;
                    switch (b->kind) {
                        case NodeKind::BuiltinType:
                        case NodeKind::PointerType:
                        case NodeKind::ArrayType:
                        case NodeKind::MemberPointerType:
                        case NodeKind::FunctionType:
                            return false;
                        case NodeKind::NameRef:
                        case NodeKind::QualifiedName:
                            break;
                        default:
                            return true;      // TemplateId, decltype, …
                    }
                    const Declaration* other =
                        resolve_class_decl_for_concept(*b, st, eval_scope);
                    if (!other || is_cls(other)) return true;
                    if (other->kind != DeclKind::Type || other->is_template
                        || !other->introduced_scope
                        || other->introduced_scope->kind != ScopeKind::Class
                        || !other->bases.empty()) {
                        return true;
                    }
                    const auto* ctors =
                        other->introduced_scope->find_direct(other->name);
                    if (!ctors) return false;
                    for (const Declaration* c : *ctors) {
                        if (!c || !c->ast_node) return true;
                        if (c->is_template) {
                            if (ctor_template_refuses(*c, cls)) continue;
                            return true;
                        }
                        const Node& cn = *c->ast_node;
                        if (cn.children.size() < 2) return true;
                        const Node* pl = nullptr;
                        for (const auto& ch : cn.children) {
                            if (ch && ch->kind == NodeKind::ParamList) {
                                pl = ch.get();
                                break;
                            }
                        }
                        if (!pl || pl->children.empty()) continue;
                        const Node& first = *pl->children[0];
                        if (first.kind != NodeKind::ParamDecl
                            || first.children.empty() || !first.children[0]) {
                            return true;
                        }
                        const Node* fb = peel_ref_cv(first.children[0].get());
                        if (!fb) return true;
                        if (fb->kind == NodeKind::NameRef
                            || fb->kind == NodeKind::QualifiedName) {
                            const Declaration* fd =
                                resolve_class_decl_for_concept(*fb, st,
                                                               eval_scope);
                            if (!fd || is_cls(fd)) return true;
                            continue;   // a ctor from another class
                        }
                        if (fb->kind == NodeKind::BuiltinType
                            || fb->kind == NodeKind::PointerType) continue;
                        return true;
                    }
                    return false;
                };
                // Wave d10 F8 — a free operator TEMPLATE with a
                // parameter that is (a reference to, cv) a
                // simple-template-id `X<…, T, …>` of a class template
                // `X`, a template parameter `T` of its own among the
                // arguments, cannot take an object of `cls` THERE:
                // deduction from that P/A pair needs `cls` to be a
                // specialization of `X` or derived from one
                // ([temp.deduct.call]/4.3) and considers no conversion,
                // so it fails and the template is no candidate
                // ([over.match.funcs]/8). When every operand is of
                // `cls` (`t <=> t`, `t + u` with both a `cls`) one such
                // parameter refuses the template, whatever position it
                // has — the reversed synthesized candidate of a
                // comparison included; otherwise every parameter must be
                // one. `cls` is a concrete class: one with a base, or one
                // that is itself a specialization, keeps the permissive
                // answer, as does every parameter of another shape.
                // Without this every class read as having an
                // `operator<=>` / `operator+` once any `template<class
                // T1, class T2> operator<=>(const pair<T1, T2>&, …)` was
                // declared (`requires(const L& t) { t <=> t; }` held for
                // a class with `<` alone).
                auto template_param_refuses = [&](const Declaration& d,
                                                  const Declaration* cls,
                                                  bool every_operand_is_cls) {
                    if (!cls || !cls->bases.empty() || cls->is_specialization
                        || cls->specialization_of) {
                        return false;
                    }
                    const Node* td = d.template_decl_node;
                    if (!td || td->kind != NodeKind::TemplateDecl
                        || td->children.empty() || !td->children[0]
                        || td->children[0]->kind != NodeKind::TemplateParamList) {
                        return false;
                    }
                    std::vector<std::string_view> tparams;
                    for (const auto& tp : td->children[0]->children) {
                        if (!tp || tp->kind != NodeKind::TemplateTypeParam)
                            continue;
                        for (const auto& c : tp->children) {
                            if (c && c->kind == NodeKind::NameRef) {
                                tparams.push_back(c->text);
                                break;
                            }
                        }
                    }
                    if (tparams.empty()) return false;
                    const Node* pl = nullptr;
                    for (const auto& ch : d.ast_node->children) {
                        if (ch && ch->kind == NodeKind::ParamList) {
                            pl = ch.get();
                            break;
                        }
                    }
                    if (!pl || pl->children.empty()) return false;
                    // Is this parameter a deduced `X<…, T, …>` of a class
                    // template that `cls` provably is no specialization of?
                    auto refuses_cls = [&](const Node& pd) {
                        if (pd.kind != NodeKind::ParamDecl || pd.children.empty()
                            || !pd.children[0]) {
                            return false;
                        }
                        const Node* b = peel_ref_cv(pd.children[0].get());
                        if (!b || b->kind != NodeKind::TemplateId
                            || b->children.size() < 2 || !b->children[0]
                            || !b->children[1]
                            || b->children[0]->kind != NodeKind::NameRef) {
                            return false;
                        }
                        const Declaration* x = resolve_class_decl_for_concept(
                            *b, st, d.owning_scope);
                        if (!x || x == cls || x->kind != DeclKind::Type
                            || !x->is_template || !x->ast_node
                            || x->ast_node->kind != NodeKind::ClassDecl) {
                            return false;
                        }
                        // `T` or a pack expansion `Ts...` of one.
                        for (const auto& arg : b->children[1]->children) {
                            const Node* a = arg.get();
                            if (a && a->kind == NodeKind::PackExpansion
                                && !a->children.empty()) {
                                a = a->children[0].get();
                            }
                            if (!a || a->kind != NodeKind::NameRef) continue;
                            for (std::string_view n : tparams) {
                                if (a->text == n) return true;
                            }
                        }
                        return false;
                    };
                    for (const auto& pd : pl->children) {
                        if (!pd) return false;
                        const bool r = refuses_cls(*pd);
                        if (r && every_operand_is_cls) return true;
                        if (!r && !every_operand_is_cls) return false;
                    }
                    return !every_operand_is_cls;
                };
                // A free `operator<op>` on the scope chain that could
                // take `cls` on either side.
                auto free_operator_may_accept = [&](const Scope* from,
                                                    const Declaration* cls,
                                                    bool every_operand_is_cls) {
                    auto bucket_may_accept =
                        [&](const std::vector<Declaration*>* hit) {
                        if (!hit) return false;
                        for (const Declaration* d : *hit) {
                            if (d && d->ast_node && d->is_template
                                && template_param_refuses(
                                       *d, cls, every_operand_is_cls)) {
                                continue;
                            }
                            if (!d || !d->ast_node || d->is_template) return true;
                            const Node& fn = *d->ast_node;
                            const Node* pl = nullptr;
                            for (const auto& ch : fn.children) {
                                if (ch && ch->kind == NodeKind::ParamList) {
                                    pl = ch.get();
                                    break;
                                }
                            }
                            if (!pl) return true;
                            for (const auto& pd : pl->children) {
                                if (!pd || pd->kind != NodeKind::ParamDecl
                                    || pd->children.empty()
                                    || !pd->children[0]) return true;
                                if (param_may_take(pd->children[0].get(), cls)) {
                                    return true;
                                }
                            }
                        }
                        return false;
                    };
                    // using-directives are TRANSITIVE
                    // ([namespace.udir]/4: `using namespace mid;` where
                    // `mid` itself says `using namespace a;` makes `a`'s
                    // members visible); one level read a valid
                    // `x < y` over `a::operator<` as ill-formed once the
                    // comparisons were probed.
                    std::vector<const Scope*> seen;
                    std::function<bool(const Scope*, int)> nominated =
                        [&](const Scope* u, int depth) -> bool {
                        if (!u || depth > 16) return false;
                        for (const Scope* s : seen) if (s == u) return false;
                        seen.push_back(u);
                        if (bucket_may_accept(u->find_direct(key))) return true;
                        for (const Scope* v : u->using_directives) {
                            if (nominated(v, depth + 1)) return true;
                        }
                        return false;
                    };
                    for (const Scope* sc = from; sc; sc = sc->parent) {
                        if (bucket_may_accept(sc->find_direct(key))) return true;
                        for (const Scope* u : sc->using_directives) {
                            if (nominated(u, 0)) return true;
                        }
                    }
                    return false;
                };
                // Conversion functions key as `operator <type>` (a space after
                // the keyword); punctuation operators do not. Of the built-in
                // operators only `==` and `!=` take a `std::nullptr_t`.
                auto converts_to_operand = [&e](std::string_view key) {
                    constexpr std::string_view null = "decltype(nullptr)";
                    return key.size() > 9 && key.substr(0, 9) == "operator "
                        && (e.punct_id == PunctuatorId::Equal || e.punct_id == PunctuatorId::NotEqual
                            || key.size() < null.size()
                            || key.substr(key.size() - null.size()) != null);
                };
                // (The class of a closure does not declare its one.)
                const auto closure_converts = [](const Scope& cs) {
                    return cs.owning_decl && cs.owning_decl->ast_node
                        && cs.owning_decl->ast_node->lambda_pointer_conversion == LambdaPointerConversion::Available;
                };
                auto has_conversion_function = [&](const Scope& cs) {
                    if (closure_converts(cs)) return true;
                    for (const auto& kv : cs.by_name) {
                        if (converts_to_operand(kv.first) && !kv.second.empty()) return true;
                    }
                    return false;
                };
                // #3027 — the conversion functions a BUILT-IN candidate's
                // parameter may be initialized through: its parameters are
                // copy-initialized ([over.match.oper]/7, [over.best.ics]),
                // and an `explicit` conversion function is no candidate
                // there ([over.match.copy]/1.2, [over.match.conv]/1.1) —
                // `explicit operator bool()` gives `c <=> c` / `c < c` no
                // built-in reading. One not stamped `explicit` counts.
                auto has_implicit_conversion_function = [&](const Scope& cs) {
                    if (closure_converts(cs)) return true;
                    for (const auto& kv : cs.by_name) {
                        if (!converts_to_operand(kv.first)) continue;
                        for (const Declaration* d : kv.second) {
                            if (!d || !d->is_explicit) return true;
                        }
                    }
                    return false;
                };
                // #1152 — both operands BUILTIN: the built-in operator
                // is the only candidate ([over.match.oper]/1 — no
                // class or enum operand, no user operator considered),
                // so its operand rules decide the requirement
                // ([expr.mul]/2-4, [expr.add]/1-2, [expr.bit.and] …):
                // `* /` want two arithmetic operands, `% & | ^` two
                // integral ones; `+` takes two arithmetic operands or
                // an object pointer and an integer, `-` also two
                // object pointers. Anything else this does not model
                // (an enum, `nullptr_t`, `void*`, a function pointer)
                // keeps the walker's permissive default. The
                // comparisons are not modelled here (pointer / enum /
                // mixed-sign rules) — two builtin operands of one stay
                // permissive.
                // The template `operator()` of an object, `f(t) - f(t)`, is found by its instances.
                const auto operand_type = [&](const Node& operand) {
                    NodePtr type = infer_operand_type(operand, st, eval_scope);
                    return type ? std::move(type) : infer_operand_type(operand, st, eval_scope, st.instance_registry());
                };
                if (!is_cmp) {
                    enum Cat { kUnknown, kIntegral, kFloating, kObjPtr };
                    auto cat_of = [&](const Node* t) -> Cat {
                        const Node* b = peel_ref_cv(t);
                        if (b && (b->kind == NodeKind::NameRef
                                  || b->kind == NodeKind::QualifiedName)) {
                            b = peel_ref_cv(peel_type_alias_chain(
                                b, st, eval_scope, nullptr));
                        }
                        if (!b) return kUnknown;
                        if (b->kind == NodeKind::PointerType) {
                            const Node* pe = b->children.empty()
                                ? nullptr : peel_ref_cv(b->children[0].get());
                            if (!pe) return kUnknown;
                            if (pe->kind == NodeKind::BuiltinType
                                && semantics::sizeof_of_type_ast(*pe, st.target_info()) <= 0) {
                                return kUnknown;            // void*
                            }
                            if (pe->kind == NodeKind::FunctionType) {
                                return kUnknown;
                            }
                            return kObjPtr;
                        }
                        if (b->kind != NodeKind::BuiltinType) return kUnknown;
                        switch (b->keyword_id) {
                            case KeywordId::Float: case KeywordId::Double:
                            case KeywordId::Float16: case KeywordId::BFloat16:
                            case KeywordId::Float32: case KeywordId::Float64:
                            case KeywordId::Float128:
                            case KeywordId::GnuFloat128:
                                return kFloating;
                            default:
                                break;
                        }
                        return semantics::sizeof_of_type_ast(*b, st.target_info()) > 0 ? kIntegral : kUnknown;
                    };
                    NodePtr lt = operand_type(*e.children[0]);
                    NodePtr rt = lt ? operand_type(*e.children[1]) : nullptr;
                    const Cat lc = lt ? cat_of(lt.get()) : kUnknown;
                    const Cat rc = rt ? cat_of(rt.get()) : kUnknown;
                    if (lc != kUnknown && rc != kUnknown) {
                        const bool la = lc != kObjPtr, ra = rc != kObjPtr;
                        bool ok = false;
                        switch (e.punct_id) {
                            case PunctuatorId::Plus:
                                ok = (la && ra) || (lc == kObjPtr && rc == kIntegral)
                                     || (lc == kIntegral && rc == kObjPtr);
                                break;
                            case PunctuatorId::Minus:
                                ok = (la && ra) || (lc == kObjPtr && rc == kIntegral)
                                     || (lc == kObjPtr && rc == kObjPtr);
                                break;
                            case PunctuatorId::Star:
                            case PunctuatorId::Slash:
                                ok = la && ra;
                                break;
                            default:                 // % & | ^
                                ok = lc == kIntegral && rc == kIntegral;
                                break;
                        }
                        if (!ok) return false;
                        return true;
                    }
                }
                // #1520 — type each operand ONCE and peel it through
                // its alias chain (`requires(type t) { t + t; }` with
                // `using type = T;` in a class-template instance names
                // the class only after the chain is followed); every
                // question below — the operand's own class, the hidden
                // friends of EITHER operand's class, the namespaces ADL
                // searches — reads the same peeled type (r2: the
                // hidden-friend loop re-typed the UNPEELED alias name
                // and found no friend).
                NodePtr op_ty[2];
                const Node* op_base[2] = {nullptr, nullptr};
                const Declaration* op_cls[2] = {nullptr, nullptr};
                for (int side = 0; side < 2; ++side) {
                    op_ty[side] = operand_type(*e.children[side]);
                    if (!op_ty[side]) continue;
                    const Node* b = peel_ref_cv(op_ty[side].get());
                    if (b && (b->kind == NodeKind::NameRef
                              || b->kind == NodeKind::QualifiedName)) {
                        if (const Node* pe = peel_type_alias_chain(
                                b, st, eval_scope, nullptr)) {
                            b = peel_ref_cv(pe);
                        }
                    }
                    op_base[side] = b;
                    if (b && (b->kind == NodeKind::NameRef
                              || b->kind == NodeKind::QualifiedName
                              || b->kind == NodeKind::TemplateId)) {
                        op_cls[side] =
                            resolve_class_decl_for_concept(*b, st, eval_scope);
                    }
                }
                operands_volatile_free = op_ty[0] && op_ty[1];
                for (int side = 0; side < 2 && operands_volatile_free; ++side) {
                    for (const Node* t = op_ty[side].get(); t
                         && (t->kind == NodeKind::QualifiedType
                             || t->kind == NodeKind::ReferenceType)
                         && !t->children.empty();
                         t = t->children[0].get()) {
                        if (t->kind == NodeKind::QualifiedType
                            && t->keyword_id != KeywordId::Const) {
                            operands_volatile_free = false;
                        }
                    }
                }
                // #3027 — the walk below proves "no candidate" for a
                // concrete class with no base only. A class-template
                // specialization, a class with bases and one nested in a
                // template are decided here instead, by the operator
                // resolution's OWN candidate assembly
                // (`operator_candidates`: the members of the first
                // operand's class and of its bases, unqualified lookup
                // from the requirement, and ADL — the hidden friends of
                // every associated class, a base's included), asked for
                // every name the expression may call and, for a
                // comparison, in both operand orders (the rewritten and
                // synthesized reversed candidates, [over.match.oper]/3.4
                // — a superset, which can only keep "may accept"). The
                // requirement is unsatisfied only when every set is
                // complete and no candidate in it may be viable: a
                // non-template one by the resolver's own argument
                // ranking, a member template never, a non-member template
                // only when deducing one of its parameters `X<…, T, …>`
                // from its operand provably fails — no class among the
                // operand's class and its bases is `X` or a
                // specialization of it ([temp.deduct.call]/4.3), see
                // `template_param_refuses` — and when no built-in
                // candidate can take the operands: no operand is an
                // enumeration or of a class that has a conversion
                // function, itself or in a base ([over.match.oper]/3.3,
                // [over.built]). Any part it cannot read keeps the
                // permissive answer.
                int resolution_verdict = -1;        // -1 not asked yet
                auto resolution_proves_none = [&]() -> bool {
                    if (resolution_verdict >= 0) return resolution_verdict == 1;
                    resolution_verdict = 0;
                    // The class `c` and every base of it, transitively;
                    // false when one cannot be read (unresolved, or a
                    // template-id base the scope builder recorded as the
                    // primary template, CB-211).
                    auto class_closure = [&](const Declaration* c,
                                             std::vector<const Declaration*>& out) {
                        std::vector<const Declaration*> work{c};
                        while (!work.empty()) {
                            const Declaration* x = work.back();
                            work.pop_back();
                            if (!x || x->is_template || !x->ast_node
                                || x->ast_node->kind != NodeKind::ClassDecl
                                || !x->introduced_scope
                                || x->introduced_scope->kind != ScopeKind::Class
                                || out.size() > 64) {
                                return false;
                            }
                            if (std::find(out.begin(), out.end(), x) != out.end())
                                continue;
                            out.push_back(x);
                            for (const Declaration* b : x->bases) work.push_back(b);
                        }
                        return true;
                    };
                    std::vector<const Declaration*> closure[2];
                    bool any_class = false;
                    for (int side = 0; side < 2; ++side) {
                        const Node* b = op_base[side];
                        if (!op_ty[side] || !b) return false;
                        if (b->kind == NodeKind::PointerType) continue;
                        if (b->kind == NodeKind::BuiltinType) {
                            if (b->keyword_id == KeywordId::Auto) return false;
                            continue;
                        }
                        if (b->kind != NodeKind::NameRef
                            && b->kind != NodeKind::QualifiedName
                            && b->kind != NodeKind::TemplateId) {
                            return false;
                        }
                        const Declaration* c = class_decl_for_type(
                            *b, st, eval_scope, st.instance_registry());
                        if (!class_closure(c, closure[side])) return false;
                        for (const Declaration* x : closure[side]) {
                            if (has_implicit_conversion_function(
                                    *x->introduced_scope)) {
                                return false;
                            }
                        }
                        any_class = true;
                    }
                    if (!any_class) return false;
                    // Is `c` the class template `x`, or a specialization
                    // of it? Generous: an instance that names no primary,
                    // or one whose name is `x`'s, counts as one.
                    auto is_of_template = [&](const Declaration* c,
                                              const Declaration* x) {
                        if (c == x) return true;
                        if (c->is_specialization && !c->specialization_of)
                            return true;
                        for (const Declaration* p = c->specialization_of;
                             p; p = p->specialization_of) {
                            if (p == x || canonical_class_decl(p) == x
                                || p->name == x->name) {
                                return true;
                            }
                            if (p == p->specialization_of) break;
                        }
                        std::string_view n = c->name;
                        if (auto lt = n.find('<'); lt != std::string_view::npos)
                            n = n.substr(0, lt);
                        return n == x->name;
                    };
                    // Does deduction of the non-member operator template
                    // `d` from the operands `args` provably fail?
                    auto deduction_refuses = [&](const Declaration& d,
                                                 const std::vector<const Node*>& args) {
                        const Node* td = d.template_decl_node;
                        if (!d.ast_node || !td || td->kind != NodeKind::TemplateDecl
                            || td->children.empty() || !td->children[0]
                            || td->children[0]->kind != NodeKind::TemplateParamList) {
                            return false;
                        }
                        // `tparams`: the type parameters, which deduction
                        // reads from an argument; `own`: every template
                        // parameter's name, whatever its kind.
                        std::vector<std::string_view> tparams, own;
                        for (const auto& tp : td->children[0]->children) {
                            if (!tp) continue;
                            for (const auto& c : tp->children) {
                                if (c && c->kind == NodeKind::NameRef) {
                                    own.push_back(c->text);
                                    if (tp->kind == NodeKind::TemplateTypeParam)
                                        tparams.push_back(c->text);
                                    break;
                                }
                            }
                        }
                        if (tparams.empty()) return false;
                        const Node* pl = nullptr;
                        for (const auto& ch : d.ast_node->children) {
                            if (ch && ch->kind == NodeKind::ParamList) {
                                pl = ch.get();
                                break;
                            }
                        }
                        if (!pl || pl->children.size() != args.size()) return false;
                        for (std::size_t i = 0; i < args.size(); ++i) {
                            const Node* pd = pl->children[i].get();
                            if (!pd || pd->kind != NodeKind::ParamDecl || pd->is_pack)
                                return false;
                        }
                        for (std::size_t i = 0; i < args.size(); ++i) {
                            const Node* pd = pl->children[i].get();
                            if (pd->children.empty() || !pd->children[0]) continue;
                            const Node* p = peel_ref_cv(pd->children[0].get());
                            if (!p || p->kind != NodeKind::TemplateId
                                || p->children.size() < 2 || !p->children[0]
                                || !p->children[1]
                                || p->children[0]->kind != NodeKind::NameRef) {
                                continue;
                            }
                            // A head naming the template's OWN parameter
                            // (`template<template<class> class TT, class
                            // T> … const TT<T>&`) is deduced, not looked up:
                            // resolved from the owning scope it would find
                            // a namespace-scope `TT` it hides, and refuse
                            // every operand that is no specialization of
                            // that one.
                            if (std::find(own.begin(), own.end(),
                                          p->children[0]->text) != own.end()) {
                                continue;
                            }
                            const Declaration* x = resolve_class_decl_for_concept(
                                *p, st, d.owning_scope);
                            if (!x || x->kind != DeclKind::Type || !x->is_template
                                || !x->ast_node
                                || x->ast_node->kind != NodeKind::ClassDecl) {
                                continue;
                            }
                            // A template parameter in a deduced context of
                            // an argument: the argument itself, or inside a
                            // function type (`function<R(Args...)>`), a
                            // pointer, reference, cv or pack-expansion form
                            // or a nested template-id's arguments
                            // ([temp.deduct.type]/8). Any other form — a
                            // nested-name-specifier, a decltype — is not
                            // looked into.
                            std::function<bool(const Node*)> deducible =
                                [&](const Node* a) -> bool {
                                if (!a) return false;
                                switch (a->kind) {
                                case NodeKind::NameRef:
                                    for (std::string_view n : tparams)
                                        if (a->text == n) return true;
                                    return false;
                                case NodeKind::TemplateId:
                                    return a->children.size() >= 2
                                        && deducible(a->children[1].get());
                                case NodeKind::PackExpansion:
                                case NodeKind::PointerType:
                                case NodeKind::ReferenceType:
                                case NodeKind::QualifiedType:
                                case NodeKind::FunctionType:
                                case NodeKind::ParamList:
                                case NodeKind::ParamDecl:
                                case NodeKind::TemplateArgList:
                                    for (const auto& c : a->children)
                                        if (deducible(c.get())) return true;
                                    return false;
                                default:
                                    return false;
                                }
                            };
                            bool deduced = false;
                            for (const auto& arg : p->children[1]->children)
                                deduced = deduced || deducible(arg.get());
                            if (!deduced) continue;
                            const int side = args[i] == e.children[0].get() ? 0 : 1;
                            if (closure[side].empty()) continue;   // not a class
                            bool matches = false;
                            for (const Declaration* c : closure[side])
                                matches = matches || is_of_template(c, x);
                            if (!matches) return true;
                        }
                        return false;
                    };
                    // Can no implicit conversion sequence take an operand
                    // of class type to its parameter of the non-template
                    // candidate `d` (`param_may_take` over the operand's
                    // class and bases: none of them has a conversion
                    // function, checked above)? `first` skips the
                    // operands a member's object parameter takes. Only
                    // parameter types the resolver pinned are read: a
                    // name looked up again from here could find another
                    // class.
                    auto params_refuse = [&](const Declaration& d,
                                             const std::vector<const Node*>& args,
                                             std::size_t first) {
                        if (!d.ast_node) return false;
                        const Node* pl = nullptr;
                        for (const auto& ch : d.ast_node->children) {
                            if (ch && ch->kind == NodeKind::ParamList) {
                                pl = ch.get();
                                break;
                            }
                        }
                        if (!pl || pl->children.size() + first != args.size())
                            return false;
                        for (std::size_t i = first; i < args.size(); ++i) {
                            const Node* pd = pl->children[i - first].get();
                            if (!pd || pd->kind != NodeKind::ParamDecl || pd->is_pack
                                || pd->children.empty() || !pd->children[0]) {
                                return false;
                            }
                        }
                        for (std::size_t i = first; i < args.size(); ++i) {
                            const int side = args[i] == e.children[0].get() ? 0 : 1;
                            if (closure[side].empty()) continue;   // not a class
                            const Node* pt =
                                pl->children[i - first]->children[0].get();
                            const Node* pb = peel_ref_cv(pt);
                            if (!pb) continue;
                            if (pb->kind == NodeKind::NameRef
                                || pb->kind == NodeKind::QualifiedName) {
                                const Declaration* pin = pb->resolved_decl;
                                if (!pin && pb->kind == NodeKind::QualifiedName
                                    && !pb->children.empty() && pb->children.back())
                                    pin = pb->children.back()->resolved_decl;
                                if (!pin) continue;
                            }
                            if (!param_may_take(pt, closure[side].front(),
                                                &closure[side])) {
                                return true;
                            }
                        }
                        return false;
                    };
                    const std::vector<const Node*> ab{e.children[0].get(),
                                                      e.children[1].get()};
                    const std::vector<const Node*> ba{ab[1], ab[0]};
                    auto non_member_refused = [&](const Declaration* d,
                                                  const std::vector<const Node*>& args) {
                        if (!d) return false;
                        // #3033 round 2 — a template deduction does not
                        // refuse is still no candidate when the resolver's
                        // own ranking proves it unviable: its `requires`
                        // clause decided false for the deduced arguments
                        // ([over.match.viable]/3) — `operator<=>(const
                        // duration<R1, P1>&, const duration<R2, P2>&)
                        // requires three_way_comparable<common_type_t<R1,
                        // R2>>` over a rep without `<=>`.
                        const bool refused = d->is_template
                            ? (deduction_refuses(*d, args)
                               || operator_template_provably_unviable(
                                      st, d, args, eval_scope,
                                      st.instance_registry()))
                            : params_refuse(*d, args, 0)
                                  || !operator_candidate_may_be_viable(
                                         st, d, false, args, eval_scope);
                        if (!refused && std::getenv("CPPLET_DBG_SFINAE")) {
                            std::fprintf(stderr, "requires-op: %s keeps a "
                                         "candidate: %s%s%s%s%s at %u:%u\n",
                                         std::string(d->name).c_str(),
                                         d->is_template ? "template " : "",
                                         d->is_specialization ? "spec " : "",
                                         d->specialization_of ? "of-primary " : "",
                                         d->template_decl_node ? "" : "no-tdecl ",
                                         d->ast_node ? "" : "(no ast)",
                                         d->ast_node ? (unsigned)d->ast_node->start_loc.line : 0u,
                                         d->ast_node ? (unsigned)d->ast_node->start_loc.column : 0u);
                        }
                        return refused;
                    };
                    for (const std::string& k : keys) {
                        // The non-member candidates are found by unqualified
                        // lookup from the requires-expression's DEFINITION
                        // context, not from `eval_scope` (a concept in
                        // namespace `cc` sees `cc::operator<`), and through
                        // inline namespaces beside a direct declaration, which
                        // `operator_candidates` misses (wave d11 RV-H g12d,
                        // g12f, g12g). So "none" is proved over a superset:
                        // every non-member `k` the TU declares, the bound
                        // `operator_candidates` itself uses when it has no
                        // scope (w118 r7). The scoped set stays in for the
                        // hidden friends ADL finds.
                        // A friend defined in its class is no part of it:
                        // ordinary lookup never finds it, and ADL finds
                        // only those of associated classes, which the
                        // scoped set holds ([basic.lookup.argdep]/4).
                        std::vector<const Declaration*> tu_wide, friends;
                        for (const auto& up : st.all_decls()) {
                            const Declaration* d = up.get();
                            if (!d) continue;
                            for (const Declaration* f : d->hidden_friends)
                                if (f && f->name == k) friends.push_back(f);
                        }
                        for (const auto& up : st.all_decls()) {
                            const Declaration* d = up.get();
                            if (!d || d->name != k || d->kind != DeclKind::Function)
                                continue;
                            if (d->owning_scope
                                && d->owning_scope->kind == ScopeKind::Class)
                                continue;
                            if (std::find(friends.begin(), friends.end(), d)
                                != friends.end())
                                continue;
                            tu_wide.push_back(d);
                        }
                        for (int order = 0; order < (is_cmp ? 2 : 1); ++order) {
                            const std::vector<const Node*>& args = order ? ba : ab;
                            const OperatorCandidates cands = operator_candidates(
                                st, args, eval_scope, k, st.instance_registry());
                            if (!cands.complete) return false;
                            for (const Declaration* d : cands.members) {
                                if (!d || d->is_template) return false;
                                if (params_refuse(*d, args, 1)) continue;
                                if (operator_candidate_may_be_viable(
                                        st, d, true, args, eval_scope)) {
                                    return false;
                                }
                            }
                            for (const Declaration* d : cands.non_members)
                                if (!non_member_refused(d, args)) return false;
                            for (const Declaration* d : tu_wide)
                                if (!non_member_refused(d, args)) return false;
                        }
                    }
                    resolution_verdict = 1;
                    return true;
                };
                auto proves_none_fallback = [&]() {
                    if (!resolution_proves_none()) return false;
                    if (std::getenv("CPPLET_DBG_SFINAE")) {
                        std::fprintf(stderr, "requires-op: REJECT %s by the "
                                     "candidate assembly at %u:%u\n",
                                     std::string(punct_spelling(e.punct_id)).c_str(),
                                     (unsigned)e.start_loc.line,
                                     (unsigned)e.start_loc.column);
                    }
                    return true;
                };
                for (int side = 0; side < 2; ++side) {
                    if (!op_ty[side]) {                      // can't type — permissive
                        req_undecided = true;
                        continue;
                    }
                    const Node* base = op_base[side];
                    if (!base || (base->kind != NodeKind::NameRef
                                  && base->kind != NodeKind::QualifiedName)) {
                        // builtin / template / unknown
                        if (base && base->kind == NodeKind::TemplateId
                            && proves_none_fallback()) {
                            return false;
                        }
                        continue;
                    }
                    const Declaration* cls = op_cls[side];
                    if (!cls || cls->kind != DeclKind::Type || cls->is_template
                        || !cls->introduced_scope
                        || cls->introduced_scope->kind != ScopeKind::Class) {
                        // A name that resolves to no class body at all
                        // (an unresolved name, an alias the peel could
                        // not follow) is an operand the walker cannot
                        // see; an enum / class template is a shape it
                        // deliberately does not model — both pass, only
                        // the first is unknown.
                        if (proves_none_fallback()) return false;
                        if (!cls || cls->kind == DeclKind::TypeAlias) {
                            req_undecided = true;
                        }
                        continue;
                    }
                    // An ENUM operand has built-in candidates (its
                    // promotion / the comparison of its own type) —
                    // not modelled, so it never proves anything.
                    if (cls->ast_node
                        && cls->ast_node->kind == NodeKind::EnumDecl) {
                        continue;
                    }
                    const Scope* cs = cls->introduced_scope;
                    if (bases_may_hide_member(cs)) {
                        if (proves_none_fallback()) return false;
                        continue;
                    }
                    if (has_conversion_function(*cs)) {
                        if (proves_none_fallback()) return false;
                        continue;
                    }
                    // H2 — a member of the OTHER operand's class is a
                    // candidate too: the LEFT one's always (`a + b` with
                    // only `A::operator+(B)` read ill-formed on b's side
                    // before), either one's for a rewritten comparison.
                    // A class the walker cannot see through (bases, a
                    // conversion function, a specialization, whose body is
                    // not that of its template) leaves the set unproven.
                    bool other_unproven = false;
                    {
                        const Declaration* oc = op_cls[1 - side];
                        if (oc && (oc->is_template || (op_base[1 - side]
                                       && op_base[1 - side]->kind == NodeKind::TemplateId)))
                            other_unproven = true;
                        if (oc && oc != cls && oc->introduced_scope
                            && oc->introduced_scope->kind == ScopeKind::Class
                            && (bases_may_hide_member(oc->introduced_scope)
                                || has_conversion_function(*oc->introduced_scope))) {
                            other_unproven = true;
                        }
                    }
                    if (other_unproven) {
                        if (proves_none_fallback()) return false;
                        continue;
                    }
                    bool none_for_any_key = true;
                    for (const std::string& k : keys) {
                    key = k;
                    if (const auto* hit = cs->find_direct(key);
                        hit && !hit->empty()) { none_for_any_key = false; break; }
                    if (side == 1 || is_cmp) {
                        const Declaration* oc = op_cls[1 - side];
                        const auto* ohit = (oc && oc->introduced_scope)
                            ? oc->introduced_scope->find_direct(key) : nullptr;
                        if (ohit && !ohit->empty()) { none_for_any_key = false; break; }
                    }
                    // Hidden friends (`friend I operator-(I, I)` defined
                    // in-class) are not in the class scope's buckets;
                    // ADL finds them through EITHER operand's class.
                    bool hidden = false;
                    for (int other = 0; other < 2 && !hidden; ++other) {
                        const Declaration* oc = op_cls[other];
                        if (!oc) continue;
                        for (const Declaration* hf : oc->hidden_friends) {
                            if (hf && hf->name == key) { hidden = true; break; }
                        }
                    }
                    if (hidden) { none_for_any_key = false; break; }
                    const bool every_operand_is_cls =
                        op_cls[0] == cls && op_cls[1] == cls;
                    if (free_operator_may_accept(eval_scope, cls,
                                                 every_operand_is_cls)) { none_for_any_key = false; break; }
                    // ADL leg. [basic.lookup.argdep]/4 ignores
                    // using-directives in an associated namespace, but
                    // free_operator_may_accept follows them: that can only
                    // read "may accept" where clang says unsatisfied
                    // (permissive), never reject a valid program.
                    if (free_operator_may_accept(cls->owning_scope, cls,
                                                 every_operand_is_cls)) { none_for_any_key = false; break; }
                    // r2 — ADL also searches the namespaces associated
                    // with the OTHER operand ([basic.lookup.argdep]/2):
                    // `nb::operator-(na::A, nb::B)` is found for
                    // `a - b` through `b`. An other operand whose class
                    // cannot be resolved leaves the set unproven.
                    bool other_may = false;
                    const int other_side = 1 - side;
                    if (op_base[other_side]
                        && op_base[other_side]->kind != NodeKind::BuiltinType
                        && op_base[other_side]->kind != NodeKind::PointerType) {
                        const Declaration* oc = op_cls[other_side];
                        if (!oc) {
                            other_may = true;
                            req_undecided = true;
                        } else if (oc != cls
                                   && free_operator_may_accept(oc->owning_scope,
                                                               cls, false)) {
                            other_may = true;
                        }
                    }
                    if (other_may) { none_for_any_key = false; break; }
                    }   // keys
                    if (!none_for_any_key) continue;
                    if (std::getenv("CPPLET_DBG_SFINAE")) {
                        std::fprintf(stderr, "requires-op: REJECT %s on class %s (side %d) at %u:%u\n",
                                     key.c_str(), std::string(cls->name).c_str(), side,
                                     (unsigned)e.start_loc.line, (unsigned)e.start_loc.column);
                    }
                    return false;                            // provably no candidate
                }
            }
        }
        // #747 — a qualified member id `Cls::m` (as in `&T::foo` after
        // substitution) is ill-formed when `Cls` is a CONCRETE class
        // (resolver-pinned, not a template) with no bases and no
        // direct member `m`. Class templates, classes with bases and
        // unresolvable names keep the permissive default.
        if (e.kind == NodeKind::QualifiedName
            && member_is_named(e, MemberWanted::Any, st, eval_scope, nullptr) == Named::No)
            return false;
        if (qualified_name_provably_inaccessible(e, st, eval_scope, access_scope)
            || member_access_provably_inaccessible(e, st, eval_scope, access_scope)) return false;
        if (e.kind == NodeKind::QualifiedName && e.children.size() == 2
            && e.children[0] && e.children[1]
            && e.children[1]->kind == NodeKind::NameRef
            && (e.children[0]->kind == NodeKind::NameRef
                || e.children[0]->kind == NodeKind::QualifiedName)) {
            const Declaration* cls =
                resolve_class_decl_for_concept(*e.children[0], st, eval_scope);
            if (cls && cls->kind == DeclKind::Type && !cls->is_template
                && cls->introduced_scope
                && cls->introduced_scope->kind == ScopeKind::Class
                && !bases_may_hide_member(cls->introduced_scope)) {
                const auto* hit =
                    cls->introduced_scope->find_direct(conversion_function_member_key(
                        cls->introduced_scope, *e.children[1],
                        st.target_info()));
                if (!hit || hit->empty()) return false;
            }
        }
        if (e.kind == NodeKind::MemberAccess
            && e.children.size() == 2
            && e.children[1]
            && e.children[1]->kind == NodeKind::NameRef) {
            NodePtr recv_ty = infer_operand_type(*e.children[0], st, eval_scope);
            // `static_cast<T&&>(t)` and friends — `infer_type`
            // doesn't model NamedCast yet, but the target type
            // (the first child of the cast) IS the cast's static
            // type after substitute. Use it directly so concepts
            // like `__member_begin<T>` (which write
            // `static_cast<T&&>(t).begin()`) can SFINAE-check the
            // member access.
            if (!recv_ty
                && e.children[0]
                && e.children[0]->kind == NodeKind::NamedCast
                && !e.children[0]->children.empty()
                && e.children[0]->children[0]) {
                recv_ty = deep_copy(*e.children[0]->children[0]);
            }
            if (!recv_ty) {             // can't infer — permissive
                req_undecided = true;
                return true;
            }
            const Node* base = peel_ref_cv(recv_ty.get());
            if (e.punct_id == PunctuatorId::Arrow
                && base && base->kind == NodeKind::PointerType
                && !base->children.empty()) {
                base = peel_ref_cv(base->children[0].get());
            } else if (e.punct_id == PunctuatorId::Arrow) {
                // `x->m` of a class is a member of what its `operator->` gives
                // ([over.ref]/1): operands_provably_refused has looked there.
                return true;
            }
            if (!base) {             // couldn't infer — permissive
                req_undecided = true;
                return true;
            }
            // Reject member access on a non-class base — `int.begin()`,
            // `int*.x`, `(int[3]).begin()` (without `.` going through
            // array decay) are all ill-formed. The well_formed verdict
            // here drives concept SFINAE so a false here is what makes
            // `__member_begin<int>` (and therefore `range<int>`)
            // evaluate to `false` rather than getting the permissive
            // pass that the previous early-return granted.
            if (base->kind == NodeKind::BuiltinType
                || base->kind == NodeKind::PointerType
                || base->kind == NodeKind::ArrayType
                || base->kind == NodeKind::ReferenceType
                || base->kind == NodeKind::FunctionType
                || base->kind == NodeKind::MemberPointerType) {
                return false;
            }
            const Scope* const member_scope = members_of_object(*base);
            if (!member_scope) return true;
            const auto* hit =
                member_scope->find_direct(conversion_function_member_key(
                    member_scope, *e.children[1], st.target_info()));
            if ((!hit || hit->empty())
                && no_base_has_member(member_scope, *e.children[1])) {
                return false;
            }
            // [expr.ref]/7: a nested type is no member that `.` can name.
            if (hit && !hit->empty()
                && std::all_of(hit->begin(), hit->end(), [](const Declaration* d) {
                       return d && (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias); })) return false;
        }
        return true;
    };

    auto check_substitute_ok = [&](const Node& expr) -> bool {
        SubstitutionResult sub = substitute(expr, mapping, pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree || calls_against_typename(expr, mapping, pack_mapping, st, eval_scope)) return false;
        if (!tree_has_dependent_name_ref(*sub.tree)
            && request_qualifying_classes(*sub.tree, st)) req_undecided = true;
        name_own_statics_of_instance(*sub.tree, definition_scope, eval_scope, st);
        if (names_misused_member(*sub.tree, MemberUse::Value, st, eval_scope, access_scope)) return false;
        name_constructed_types(*sub.tree, st, eval_scope);
        return well_formed(*sub.tree) && !names_no_one_function(*sub.tree, st, eval_scope)
            && !expression_names_ill_formed_type(*sub.tree, {}, {}, st, eval_scope);
    };

    // #2846 — the body's siblings are read one REQUIREMENT at a
    // time, as `requirement_extent` groups them: the same splitter the
    // overload picker's normal-form request walk uses, so the two can
    // never disagree about where a requirement ends (`{ e } noexcept ->
    // C` used to leave `-> C` unchecked and read `C` as a simple
    // requirement of its own).
    for (std::size_t i = 0, n = 0; i < body.children.size(); i += n) {
        n = requirement_extent(body, i);
        const Node* c = body.children[i].get();

        // `typename Type;` — type requirement. Substitute the type
        // expression; require both `ok` and a Type-shaped result, and
        // — when the type names a qualified member (`T::name`) —
        // confirm that the resolved base class actually has a member
        // type of that name. Without the membership check, traits
        // like `uses_allocator<T, A>` (defined via `requires { typename
        // T::allocator_type; }`) silently accept any T, since the
        // structural substitution always produces a well-shaped
        // QualifiedName regardless of whether the inner name exists.
        if (c->kind == NodeKind::TokenKw
            && c->keyword_id == KeywordId::Typename) {
            if (n < 2) return {false, c};
            const Node* next = body.children[i + 1].get();
            if (next->kind == NodeKind::ExprStmt && !next->children.empty()) {
                const Node& type_expr = *next->children[0];
                SubstitutionResult sub = substitute(type_expr, mapping,
                                                      pack_mapping, st.target_info());
                if (!sub.ok || !sub.tree
                    || !is_type_shaped(sub.tree->kind)) {
                    return {false, next};
                }
                // #2150 — an alias-template-id whose expansion is
                // provably ill-formed (a `decltype` of a call with no
                // viable candidate) names no type.
                // So does a member of a class with such an argument (`typename id<decltype(…)>::type`).
                if (!tree_has_dependent_name_ref(*sub.tree)
                    && (type_provably_ill_formed(*sub.tree, st, eval_scope)
                        || (sub.tree->kind == NodeKind::QualifiedName
                            && std::any_of(sub.tree->children.begin(), sub.tree->children.end(), [&](const NodePtr& c) {
                                   return c && c->kind == NodeKind::TemplateId
                                       && type_provably_ill_formed(*c, st, eval_scope); })))) {
                    return {false, next};
                }
                // Member-type existence check for `T::name` shape.
                // Peel through cv / ref to land on the base class
                // type, then look up the trailing name in the
                // class's `introduced_scope`. Falls through (permissive)
                // when the base isn't a recognised class — e.g. a
                // dependent / template-id receiver whose scope we
                // can't yet introspect.
                const Named named = member_is_named(*sub.tree, MemberWanted::Type, st, eval_scope,
                                                    access_scope);
                if (named == Named::No) return {false, next};
                if (named == Named::Waiting) req_undecided = true;
                if (named == Named::Undecided
                    && sub.tree->kind == NodeKind::QualifiedName
                    && sub.tree->children.size() == 2
                    && sub.tree->children.back()
                    && sub.tree->children.back()->kind == NodeKind::NameRef) {
                    const Node* base = sub.tree->children[0].get();
                    const Node* leaf = sub.tree->children.back().get();
                    bool peeled_template_id = false;
                    if (base && base->kind == NodeKind::TemplateId
                        && !base->children.empty()
                        && base->children[0]) {
                        base = base->children[0].get();
                        peeled_template_id = true;
                    }
                    if (base
                        && (base->kind == NodeKind::NameRef
                             || base->kind == NodeKind::QualifiedName)
                        && leaf && !leaf->text.empty()) {
                        const Declaration* cls =
                            resolve_class_decl_for_concept(*base, st, eval_scope);
                        if (cls && cls->kind == DeclKind::Type
                            && cls->introduced_scope) {
                            const Scope* member_scope =
                                cls->introduced_scope;
                            if (member_scope->kind
                                    == ScopeKind::TemplateParams) {
                                for (Scope* sc : member_scope->children) {
                                    if (sc && sc->kind == ScopeKind::Class) {
                                        member_scope = sc;
                                        break;
                                    }
                                }
                            }
                            const auto* hit =
                                member_scope->find_direct(leaf->text);
                            // #1693 — for a class-template-id the check
                            // reads the PRIMARY's body, not the class
                            // the arguments select: with partial /
                            // explicit specialisations (or a base the
                            // member may come from) that is not the
                            // answer for these arguments — UNDECIDED,
                            // keeping today's value (`common_type<int,
                            // long, short>::type` reads false here).
                            const bool primary_only =
                                peeled_template_id
                                && !st.specializations_of(cls).empty();
                            if (!hit || hit->empty()) {
                                if (!bases_may_hide_member(member_scope)) {
                                    return {false, next, primary_only};
                                }
                                if (peeled_template_id) req_undecided = true;
                            } else {
                            // Confirm the hit is a type-introducing
                            // declaration (typedef / using / nested
                            // class) — a Variable / Function with the
                            // same name wouldn't satisfy a typename-
                            // requirement.
                            bool any_type = false;
                            for (const Declaration* d : *hit) {
                                if (d && (d->kind == DeclKind::Type
                                          || d->kind == DeclKind::TypeAlias)) {
                                    any_type = true;
                                    break;
                                }
                            }
                            if (!any_type) return {false, next};
                            }
                        }
                    }
                }
            }
            continue;
        }

        // `requires <bool-expr>;` — nested requirement. Recurse into
        // the constraint evaluator on the inner expression.
        if (c->kind == NodeKind::TokenKw
            && c->keyword_id == KeywordId::Requires) {
            if (n < 2) return {false, c};
            const Node* next = body.children[i + 1].get();
            if (next->kind == NodeKind::ExprStmt && !next->children.empty()) {
                ConstraintResult cr = evaluate_constraint(
                    *next->children[0], mapping, pack_mapping, st, eval_scope);
                if (cr.undecided) request_parameter_classes(*next->children[0], /*nested=*/true);
                if (!cr.satisfied) return {false, next, cr.undecided};
                if (cr.undecided) req_undecided = true;
            } else {
                req_undecided = true;   // tokens no rule has put together
            }
            continue;
        }

        // `{ expr } -> Concept;` — compound requirement. The leading
        // `{ … }` parses as a bare Block-of-Expr (not classified as
        // an InitList because no enclosing Type context fires the
        // init-list rule). Substitute the expression for well-
        // formedness, then — if there's a trailing `-> Concept` —
        // infer the substituted expression's type and check that
        // `Concept<inferred_type, …>` is satisfied.
        if (c->kind == NodeKind::Block) {
            const Node* expr_inner = (!c->children.empty())
                                        ? c->children[0].get() : nullptr;
            if (expr_inner && !check_substitute_ok(*expr_inner)) {
                return {false, c};
            }
            // The unit's other parts (`requirement_extent`): an optional
            // `noexcept`, then an optional `-> type-constraint`. A bare
            // `{ expr };` is a one-sibling unit.
            std::size_t k = i + 1;
            if (k < i + n && body.children[k]
                && body.children[k]->kind == NodeKind::TokenKw
                && body.children[k]->keyword_id == KeywordId::Noexcept) {
                // [expr.prim.req.compound]/1.2: E must not be
                // potentially-throwing. FALSE only for a throw-expression
                // (`compound_operand_known_throwing`); otherwise
                // satisfied, as before (#2701 and the exception-spec
                // parser gaps own the general case).
                SubstitutionResult sub_e = expr_inner
                    ? substitute(*expr_inner, mapping, pack_mapping, st.target_info())
                    : SubstitutionResult{};
                if (sub_e.ok && sub_e.tree
                    && compound_operand_known_throwing(*sub_e.tree)) {
                    return {false, body.children[k].get()};
                }
                // #3166 — and for a value-initialisation `T()` / `T{}`
                // whose constructor's verdict is the written
                // specification alone (`Thr() noexcept(false) {}`):
                // `value_initialization_known_throwing`. Every other
                // operand keeps the requirement satisfied — the
                // `noexcept(E)` folder's name-keyed answer (#2701) and
                // its reading of members and initialisers are not
                // trusted here.
                if (sub_e.ok && sub_e.tree
                    && (semantics::value_initialization_known_throwing(*sub_e.tree, st)
                        || expression_proven_throwing(*sub_e.tree, st, eval_scope, definition_scope))) {
                    return {false, body.children[k].get()};
                }
                if (sub_e.ok && sub_e.tree && semantics::new_or_delete_waits(*sub_e.tree, st, eval_scope))
                    req_undecided = true;
                ++k;
            }
            if (k < i + n && body.children[k]
                && body.children[k]->kind == NodeKind::TokenPunct
                && body.children[k]->punct_id == PunctuatorId::Arrow) {
                ++k;
                if (k < i + n && body.children[k]
                    && body.children[k]->kind == NodeKind::ExprStmt
                    && !body.children[k]->children.empty() && expr_inner) {
                    const Node& concept_ref = *body.children[k]->children[0];
                    const ConstraintResult result = check_compound_result_type(
                        *expr_inner, concept_ref, mapping, pack_mapping,
                        st, eval_scope, definition_scope);
                    if (result.undecided) request_parameter_classes(*expr_inner, /*nested=*/true);
                    if (!result.satisfied)
                        return {false, body.children[k].get(), result.undecided};
                    req_undecided |= result.undecided;
                }
            }
            continue;
        }

        // `expr;` — simple requirement.
        if (c->kind == NodeKind::ExprStmt) {
            if (!c->children.empty()) {
                if (!check_substitute_ok(*c->children[0])) {
                    return {false, c};
                }
            }
        } else if (c->kind != NodeKind::EmptyStmt && c->punct_id != PunctuatorId::Semicolon) {
            req_undecided = true;   // tokens no rule has put together
        }
    }
    // What waits for a class it has asked for has no verdict before the class is made.
    return {true, nullptr, req_undecided || class_requests_waited_for() != asked};
}

// Byte size of a type-shape AST node — see
// `semantics::sizeof_of_type_ast` (fold_constants.h), which is the
// single definition shared with the canonical-name NTTP folder.
using semantics::sizeof_of_type_ast;

bool holds_decltype(const Node& n) {
    return n.kind == NodeKind::DecltypeExpr
        || std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && holds_decltype(*c); });
}

// The types the `decltype`s of `slot` denote in their place; false when one is not known.
bool answer_decltypes(NodePtr& slot, SymbolTable& st, const Scope* scope) {
    if (slot->kind == NodeKind::DecltypeExpr) {
        NodePtr type = infer_decltype_type(*slot, st, scope, st.instance_registry());
        if (!type || type_contains_auto_anchor(*type) || tree_has_dependent_name_ref(*type)
            || holds_decltype(*type) || semantics::is_undeduced_class(*type, scope)
            || semantics::has_undeduced_argument(*type, scope)) return false;
        slot = std::move(type);
        return true;
    }
    return std::all_of(slot->children.begin(), slot->children.end(),
                       [&](NodePtr& c) { return !c || answer_decltypes(c, st, scope); });
}

bool inline_static_member_constants(Node& n, SymbolTable& st, const Scope* scope, int depth);
bool fold_sizeof_in_place(Node& n, SymbolTable& st, const Scope* scope, const SubstitutionMap& mapping,
                          const SubstitutionPackMap& packs);

// H2 (#2050) — the initializer of the static constant data member a
// substituted `C::m` / `Tmpl<args>::m` atom operand names, with the
// class's template arguments substituted into it; null when it is
// anything else. [expr.const]/5.9: a static data member declared
// `constexpr` (or a `const` integral one with an initializer) is
// usable in a constant expression, so `P2::num % P::num == 0` over
// `template<long N> struct R { static constexpr long num = N; }` is a
// DECIDABLE atom — it read UNDECIDED (an unpinned member leaf), and
// the fail-open answer crowned a ctor template the clause excludes.
// One-sided: a class that cannot be resolved, a template-id whose
// specialisation pick is ambiguous / undecided or whose arguments are
// still dependent, a member that is not a single constant variable,
// or an initializer still naming a template parameter → null, and the
// atom stays undecided exactly as before. The pick is the
// instantiator's own (`select_specialization`), so a partial
// specialisation's member is the one read.
NodePtr static_member_constant(const Node& qn, SymbolTable& st,
                               const Scope* scope) {
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2 || !qn.children[0]
        || !qn.children.back() || qn.children.back()->kind != NodeKind::NameRef) {
        return nullptr;
    }
    // `H<T>::period::den`: the class is what the components before name.
    NodePtr prefix;
    if (qn.children.size() > 2) {
        prefix = std::make_unique<Node>();
        prefix->kind = NodeKind::QualifiedName;
        for (std::size_t k = 0; k + 1 < qn.children.size(); ++k) {
            if (!qn.children[k]) return nullptr;
            prefix->children.push_back(deep_copy(*qn.children[k]));
        }
        prefix->resolved_decl = prefix->children.back()->resolved_decl;
    }
    // `milli::den`: the class an alias names (#3238), whatever its cv.
    const Node* named = ast_helpers::peel_cv(peel_type_alias_chain(
        prefix ? prefix.get() : qn.children[0].get(), st, scope, st.instance_registry()));
    NodePtr reduced = named && named->kind == NodeKind::TemplateId
        ? try_reduce_alias_template_id(*named, st) : nullptr;
    if (reduced)
        named = ast_helpers::peel_cv(peel_type_alias_chain(reduced.get(), st, scope,
                                                           st.instance_registry()));
    if (!named) return nullptr;
    const std::string_view leaf = qn.children.back()->text;
    const Declaration* cls = resolve_class_decl_for_concept(*named, st, scope);
    NodePtr member_type;
    if (!(cls && cls->introduced_scope) && named->kind == NodeKind::QualifiedName) {   // `If<true, B, C>::type`
        const long guesses = undecided_alias_pick_count();
        member_type = reduce_member_alias_for_key(*named, st);
        if (!member_type || undecided_alias_pick_count() != guesses) return nullptr;
        named = ast_helpers::peel_cv(peel_type_alias_chain(member_type.get(), st, scope, st.instance_registry()));
        if (!named) return nullptr;
        cls = resolve_class_decl_for_concept(*named, st, scope);
    }
    if (tree_has_dependent_name_ref(*named)) return nullptr;
    const Node& qual = named->kind == NodeKind::QualifiedName && !named->children.empty()
            && named->children.back() ? *named->children.back() : *named;
    if (!cls || cls->kind != DeclKind::Type || !cls->introduced_scope) {
        return nullptr;
    }
    const Declaration* body = cls;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    SpecMatch sm;
    std::vector<NodePtr> keep;
    if (cls->is_template) {
        // Only a written template-id names an instance; a bare name of
        // a class template (the injected-class-name) is not decided.
        if (qual.kind != NodeKind::TemplateId || qual.children.size() < 2
            || !qual.children[1]
            || qual.children[1]->kind != NodeKind::TemplateArgList
            || !cls->template_decl_node
            || cls->template_decl_node->kind != NodeKind::TemplateDecl
            || cls->template_decl_node->children.empty()
            || !cls->template_decl_node->children[0]) {
            return nullptr;
        }
        const Node& params = *cls->template_decl_node->children[0];
        std::vector<const Node*> args;
        for (const auto& a : qual.children[1]->children) {
            if (!a || a->kind == NodeKind::PackExpansion) return nullptr;
            args.push_back(a.get());
            // `X<decltype(f(T{}))>`: the specialization is chosen by the type denoted.
            if (!holds_decltype(*a)) continue;
            NodePtr denoted = deep_copy(*a);
            if (!answer_decltypes(denoted, st, scope)) return nullptr;
            args.back() = denoted.get();
            keep.push_back(std::move(denoted));
        }
        // A parameter pack, the last of a primary's parameters, takes the rest.
        const std::size_t arity = params.children.size();
        const bool variadic = arity != 0 && params.children.back()
                              && params.children.back()->is_pack;
        const std::size_t single = variadic ? arity - 1 : arity;
        if (!variadic && args.size() > arity) return nullptr;
        for (std::size_t k = args.size(); k < single; ++k) {
            const Node* p = params.children[k].get();
            const Node* defv = p ? ast_helpers::template_param_default(*p)
                                 : nullptr;
            if (!defv) return nullptr;
            // A default may name an earlier parameter.
            SubstitutionResult sd = substitute(*defv, mapping, st.target_info());
            if (!sd.tree || tree_has_dependent_name_ref(*sd.tree)) {
                return nullptr;
            }
            args.push_back(sd.tree.get());
            keep.push_back(std::move(sd.tree));
            if (const Node* pn = params.children[k].get()) {
                mapping[ast_helpers::template_param_name(*pn)] = args.back();
            }
        }
        if (variadic) {
            const std::string_view nm =
                ast_helpers::template_param_name(*params.children.back());
            if (!nm.empty()) packs[nm].assign(args.begin() + single, args.end());
        }
        for (std::size_t k = 0; k < single; ++k) {
            const Node* p = params.children[k].get();
            if (!p || p->is_pack) return nullptr;
            const std::string_view nm = ast_helpers::template_param_name(*p);
            if (nm.empty()) return nullptr;
            mapping[nm] = args[k];
        }
        const long waited_before = class_requests_waited_for();
        sm = select_specialization(st, *cls, args);
        // A type among the arguments may wait for a class without an instance yet.
        if (sm.ambiguous || sm.undecided || class_requests_waited_for() != waited_before) return nullptr;
        if (sm.spec) {
            body = sm.spec;
            mapping = sm.spec_mapping;
            packs = sm.spec_pack_mapping;
        }
    }
    const Scope* ms = body->introduced_scope;
    if (!ms) return nullptr;
    if (ms->kind == ScopeKind::TemplateParams) {
        const Scope* inner = nullptr;
        for (const Scope* c : ms->children) {
            if (c && c->kind == ScopeKind::Class) { inner = c; break; }
        }
        ms = inner;
    }
    if (!ms || ms->kind != ScopeKind::Class) return nullptr;
    const auto* hit = ms->find_direct(leaf);
    if (hit && (hit->size() != 1 || !hit->front())) return nullptr;
    const Declaration* d = hit ? hit->front() : nullptr;
    if (!d && !cls->is_template) {   // what a base has
        LookupRequest req;
        req.path = {leaf};
        req.from_scope = const_cast<Scope*>(ms);
        req.kind = LookupKind::Ordinary;
        const LookupResult found = lookup(st, req);
        if (found.candidates.size() == 1 && !found.is_ambiguous
            && found.candidates[0]->owning_scope
            && found.candidates[0]->owning_scope->kind == ScopeKind::Class
            && !scope_inside_template(found.candidates[0]->owning_scope))
            d = found.candidates[0];
    }
    if (!d && !hit && ms->ast_node && ms->ast_node->kind == NodeKind::ClassDecl) {
        // `struct is_i<int> : ic<bool, true> {};`: a base that is an instance has it, made
        // or not. Of several bases each would have to be known not to (`BaseSpecList`).
        const Node* base = nullptr;
        for (const auto& c : ms->ast_node->children) {
            if (!c || c->kind != NodeKind::BaseSpec || c->children.empty()) continue;
            const KeywordId access = c->keyword_id != KeywordId::Invalid ? c->keyword_id
                : ms->ast_node->keyword_id == KeywordId::Class ? KeywordId::Private : KeywordId::Public;
            if (access == KeywordId::Public) base = c->children[0].get();
        }
        static thread_local int depth = 0;
        if (!base || depth > 64) return nullptr;
        SubstitutionResult sb = substitute(*base, mapping, packs, st.target_info());
        if (!sb.ok || !sb.tree) return nullptr;
        Node inherited;
        inherited.kind = NodeKind::QualifiedName;
        inherited.children.push_back(std::move(sb.tree));
        inherited.children.push_back(deep_copy(*qn.children.back()));
        ++depth;
        // `: If<(B::value != 0), C, B>::type`: the value of `Num<0>` chooses the base.
        Node& written = *inherited.children[0];
        inline_static_member_constants(written, st, ms, 0);
        if (!fold_sizeof_in_place(written, st, ms, {}, {})) {
            --depth;
            return nullptr;
        }
        NodePtr value = static_member_constant(inherited, st, ms);
        --depth;
        return value;
    }
    if (!d || d->kind != DeclKind::Variable || !d->is_static_member) return nullptr;
    const Node* var = d->ast_node;
    if (!var || var->kind != NodeKind::VarDecl || var->children.size() < 3
        || !var->children[2]) {
        return nullptr;
    }
    const Node* type = var->children[0].get();
    const bool const_object = type && type->kind == NodeKind::QualifiedType
                              && value_category::is_const_qualified_type(type);
    if (!d->is_constexpr && !const_object) return nullptr;
    SubstitutionResult si = substitute(*var->children[2], mapping, packs, st.target_info());
    if (si.ok && si.tree && cls->is_template && ms->ast_node && ms->ast_node->kind == NodeKind::ClassDecl)
        si.tree = semantics::with_own_members_named(std::move(si.tree), *ms->ast_node, var->children[2].get(),
                                                    qual, mapping, packs, st.target_info());
    if (!si.ok || !si.tree || tree_has_dependent_name_ref(*si.tree)) {
        return nullptr;
    }
    // `static constexpr bool v = 0;` is a `bool`, whatever the type of its initializer.
    const SubstitutionResult declared = substitute(*type, mapping, packs, st.target_info());
    const Node* const object = declared.ok && declared.tree ? ast_helpers::peel_cv(peel_type_alias_chain(
        ast_helpers::peel_cv(declared.tree.get()), st, ms, st.instance_registry())) : nullptr;
    if (object && object->kind == NodeKind::BuiltinType && object->keyword_id != KeywordId::Auto) {
        const bool is_bool = object->keyword_id == KeywordId::Bool;
        const NodePtr value = is_bool ? semantics::try_fold_constant(*si.tree, st, scope) : nullptr;
        if (value && value->kind == NodeKind::IntegerLit) {
            auto lit = std::make_unique<Node>();
            lit->kind = NodeKind::BoolLit;
            lit->keyword_id = value->int_value ? KeywordId::True : KeywordId::False;
            lit->start_loc = si.tree->start_loc;
            lit->end_loc = si.tree->end_loc;
            lit->tu_index = si.tree->tu_index;
            return lit;
        }
        const NodePtr given = infer_type(*si.tree, st, scope, st.instance_registry());
        const Node* const from = given ? ast_helpers::peel_cv(given.get()) : nullptr;
        if (si.tree->kind != NodeKind::InitList && (!from || !types_equal(*from, *object))) {
            auto cast = std::make_unique<Node>();
            cast->kind = NodeKind::CastExpr;
            cast->start_loc = si.tree->start_loc;
            cast->end_loc = si.tree->end_loc;
            cast->tu_index = si.tree->tu_index;
            cast->children.push_back(deep_copy(*object));
            cast->children.push_back(std::move(si.tree));
            return cast;
        }
    } else if (object && (object->kind == NodeKind::ArrayType || class_decl_for_type(*object, st, ms, st.instance_registry())
                          || object->kind == NodeKind::TemplateId)
               && !tree_has_dependent_name_ref(*object)) {
        // `static constexpr P p{1, 2};` is `P{1, 2}`: the list alone says no type.
        const NodeKind given = si.tree->kind;
        auto made = std::make_unique<Node>();
        made->kind = NodeKind::CallExpr;
        made->start_loc = si.tree->start_loc;
        made->end_loc = si.tree->end_loc;
        made->tu_index = si.tree->tu_index;
        made->tu_order = si.tree->tu_order;
        made->children.push_back(deep_copy(*object));
        if (given != NodeKind::InitList && given != NodeKind::ArgList) {
            auto list = std::make_unique<Node>();
            list->kind = object->kind == NodeKind::ArrayType ? NodeKind::InitList : NodeKind::ArgList;
            list->start_loc = made->start_loc;
            list->end_loc = made->end_loc;
            list->children.push_back(std::move(si.tree));
            made->children.push_back(std::move(list));
        } else {
            made->children.push_back(std::move(si.tree));
        }
        return made;
    }
    return std::move(si.tree);
}

// Replace, in place, every operand `C::m` of an already-substituted atom
// that `static_member_constant` can read by its value expression.
// Returns true when anything was replaced. Depth-bounded: an
// initializer naming another such member is inlined in turn.
bool inline_static_member_constants(Node& n, SymbolTable& st,
                                    const Scope* scope, int depth) {
    if (depth > 16) return false;
    bool changed = false;
    for (auto& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::QualifiedName && !c->resolved_decl
            && !(c->children.size() >= 2 && c->children.back()
                 && c->children.back()->resolved_decl)) {
            if (NodePtr v = static_member_constant(*c, st, scope)) {
                // `R<V::n>::b` is `V::n`, the next such member.
                for (int hop = 0; v->kind == NodeKind::QualifiedName && hop < 16; ++hop) {
                    NodePtr next = static_member_constant(*v, st, scope);
                    if (!next) break;
                    v = std::move(next);
                }
                inline_static_member_constants(*v, st, scope, depth + 1);
                c = std::move(v);
                changed = true;
                continue;
            }
        }
        if (inline_static_member_constants(*c, st, scope, depth + 1)) {
            changed = true;
        }
    }
    return changed;
}

// Rewrite every `sizeof(T)` / `alignof(T)` inside an already substituted
// atom into its IntegerLit value, in place. `sizeof(T)` parses as
// `SizeofExpr(NameRef T)`; after substitution the operand is the
// argument's type node, so the same walk covers both the SizeofExpr and
// SizeofType spellings, and `keyword_id` says which question it asks
// (an `alignof` folded as a size was the pre-T4 answer: `alignof(char[4])`
// read 4, i386's `alignof(double)` 8).
//
// #2300 T4 — the answer is the target's: a scalar's representation, and
// a class's the ONE layout engine's (`CXXABI::layout`, through
// semantics/ast_layout.cpp's description of the class), the engine the
// IR asks for the same `static_assert(sizeof(S) == 12)` — so a concept
// atom and a plain assertion agree on every target. It replaces this
// file's own walk (`layout_of_simple_class`: no base, nothing virtual, no
// `alignas`, each member aligned to its own size — an LP64 rule, wrong
// for i386's `long long` / `double` / `long double`). Operands whose
// layout isn't known (a class the description cannot state, an unpeeled
// alias, a real expression operand) are left alone — `try_fold_constant`
// then fails on the enclosing atom and the caller keeps its fail-open
// default.
// Does `n` hold a `sizeof(x)` / `alignof(x)` whose operand is a name
// pinned to a variable?
bool has_pinned_variable_sizeof(const Node& n) {
    if ((n.kind == NodeKind::SizeofExpr || n.kind == NodeKind::SizeofType)
        && n.children.size() == 1 && n.children[0]
        && n.children[0]->kind == NodeKind::NameRef
        && n.children[0]->resolved_decl
        && n.children[0]->resolved_decl->kind == DeclKind::Variable)
        return true;
    for (const auto& c : n.children)
        if (c && has_pinned_variable_sizeof(*c)) return true;
    return false;
}

// In a COPY of a constraint atom, replace the operand of every
// `sizeof(x)` / `alignof(x)` naming a pinned variable with that
// variable's declared type ([expr.sizeof]/2: a reference names its
// referenced type). Runs BEFORE `substitute`, which drops a pin to a
// declaration inside a template (C-2) — exactly the function parameter
// a trailing `requires (sizeof(x) >= 8)` names ([basic.scope.param]) —
// so the parameter's dependent type `T` is substituted with the rest
// of the atom instead of being lost with the pin (#2715). The type is
// the PIN's, never a lookup of `x` at the checking scope (a call site
// that may have its own `x`).
void replace_pinned_variable_sizeof(Node& n, SymbolTable& st) {
    for (auto& c : n.children)
        if (c) replace_pinned_variable_sizeof(*c, st);
    if ((n.kind != NodeKind::SizeofExpr && n.kind != NodeKind::SizeofType)
        || n.children.size() != 1 || !n.children[0]) return;
    const Node& op = *n.children[0];
    if (op.kind != NodeKind::NameRef || !op.resolved_decl
        || op.resolved_decl->kind != DeclKind::Variable) return;
    NodePtr type = infer_type(op, st, nullptr);   // scope-less: the pin
    if (!type) return;
    if (type->kind == NodeKind::ReferenceType && type->children.size() == 1
        && type->children[0])
        type = std::move(type->children[0]);
    n.children[0] = std::move(type);
}

}  // namespace

bool stands_after_typename(const Node& name) {
    for (const Node* n = &name; n; n = n->children.empty() ? nullptr : n->children[0].get()) {
        if (n->after_typename) return true;
        if (n->kind != NodeKind::QualifiedName && n->kind != NodeKind::TemplateId) return false;
    }
    return false;
}

MemberAnswer member_named(const Node& name, MemberWanted wanted, SymbolTable& st, const Scope* scope, const Scope* from,
                          bool make_classes) {
    return make_classes ? member_is_named_in_made_class(name, wanted, st, scope, from, nullptr)
                        : member_is_named(name, wanted, st, scope, from, nullptr, /*request=*/false);
}

MemberAnswer members_are_wanted(const std::vector<Declaration*>& members, MemberWanted wanted, bool with_arguments) {
    const auto all_are = [&](auto&& is) {
        return std::all_of(members.begin(), members.end(), [&](const Declaration* d) { return d && is(*d); });
    };
    const auto is_type = [](const Declaration& d) { return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias; };
    const auto is_template = [](const Declaration& d) { return d.is_template || d.template_decl_node; };
    switch (wanted) {
    case MemberWanted::Any:
        return Named::Yes;
    case MemberWanted::Constant:
        if (all_are([](const Declaration& d) {
                return d.kind == DeclKind::Function || (d.kind == DeclKind::Variable && !d.is_static_member); }))
            return Named::No;
        [[fallthrough]];
    case MemberWanted::Value:
        return all_are(is_type) ? Named::No : Named::Yes;
    case MemberWanted::Type:
        break;
    }
    // `using B::t;` names what the base declares.
    if (std::none_of(members.begin(), members.end(), [&](const Declaration* d) { return d && is_type(*d); }))
        return all_are([](const Declaration& d) {
                   return d.kind == DeclKind::Function || d.kind == DeclKind::Variable || d.kind == DeclKind::Enumerator; })
            ? Named::No : Named::Undecided;
    // A template is no type without its arguments.
    if (with_arguments ? std::none_of(members.begin(), members.end(), [&](const Declaration* d) { return d && is_template(*d); })
                       : all_are(is_template)) return Named::No;
    return Named::Yes;
}

bool calls_against_typename(const Node& e, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                 SymbolTable& st, const Scope* scope) {
    if (e.kind == NodeKind::RequiresExpr || e.kind == NodeKind::LambdaExpr || e.kind == NodeKind::PackExpansion) return false;
    const Node* const callee = e.kind == NodeKind::CallExpr && !e.children.empty() ? e.children[0].get() : nullptr;
    if (callee && tree_has_dependent_name_ref(*callee)
        && (callee->kind == NodeKind::QualifiedName
            || (callee->kind == NodeKind::TemplateId && callee->children[0]
                && callee->children[0]->kind == NodeKind::QualifiedName))) {
        const SubstitutionResult name = substitute(*callee, mapping, packs, st.target_info());
        NamedMember named;
        if (name.ok && name.tree
            && member_is_named_in_made_class(*name.tree, MemberWanted::Any, st, scope, nullptr, &named) == Named::Yes
            && named.all.found
            && members_are_wanted(*named.all.found, stands_after_typename(*callee) ? MemberWanted::Type : MemberWanted::Value,
                                  callee->kind == NodeKind::TemplateId || callee->children.back()->kind == NodeKind::TemplateId)
                   == Named::No) return true;
    }
    return std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) {
        return c && calls_against_typename(*c, mapping, packs, st, scope); });
}

NodePtr type_of_member_name(const Node& name, SymbolTable& st, const Scope* scope) {
    NamedMember named;
    if (member_is_named(name, MemberWanted::Any, st, scope, nullptr, &named, /*request=*/false) != Named::Yes) return nullptr;
    if (name.kind == NodeKind::TemplateId) return named.type ? type_of_member_template_id(name, *named.type, st) : nullptr;
    return type_named_by(named.type);
}

MemberWanted wanted_by_parameter(const Node* param) {
    if (!param) return MemberWanted::Any;
    if (param->kind == NodeKind::TemplateTypeParam) return MemberWanted::Type;
    if (param->kind != NodeKind::TemplateNonTypeParam) return MemberWanted::Any;
    const Node* const type = param->children.empty() ? nullptr : param->children[0].get();
    return type && type->kind == NodeKind::BuiltinType && type->keyword_id != KeywordId::Auto
        ? MemberWanted::Constant : MemberWanted::Value;
}

// The scope an atom's operands are read in: the function parameters that `atom` names
// (`requires (sizeof(x + 1L) == 8)`), with their substituted types, inside `scope`.
// `substitute` drops the pin of such a name.
const Scope* parameter_scope_of_atom(const Node& atom, const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& packs, SymbolTable& st,
                                     const Scope* scope, const Scope* function) {
    Scope* params = nullptr;
    std::unordered_set<const Declaration*> seen;
    std::function<void(const Node&)> visit = [&](const Node& n) {
        const Declaration* d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
        NodePtr pinned;
        // An exception specification's names have no pins.
        if (n.kind == NodeKind::NameRef && !d && function) {
            if (const auto* hit = function->find_direct(n.text); hit && hit->size() == 1) {
                d = hit->front();
                pinned = deep_copy(n);
                pinned->resolved_decl = const_cast<Declaration*>(d);
            }
        }
        if (d && d->kind == DeclKind::Variable && d->ast_node
            && d->ast_node->kind == NodeKind::ParamDecl && !d->ast_node->is_pack
            && seen.insert(d).second) {
            const NodePtr type = infer_type(pinned ? *pinned : n, st, nullptr);
            if (type) visit(*type);   // `decltype(x) y`: `x` first
            SubstitutionResult sub = type ? substitute(*type, mapping, packs, st.target_info())
                                          : SubstitutionResult{};
            if (sub.ok && sub.tree) {
                if (params) {
                    pin_parameters(*sub.tree, *params);
                    overload_internal::name_decltypes(sub.tree, st, params);
                }
                if (!params)
                    params = st.make_scope(ScopeKind::Function, const_cast<Scope*>(scope), &atom);
                st.make_declaration(n.text, DeclKind::Variable, params, d->ast_node)
                    ->synthesized_type = std::move(sub.tree);
            }
        }
        for (const auto& c : n.children)
            if (c) visit(*c);
    };
    visit(atom);
    return params ? one_parameter_scope(params, st) : scope;
}

void pin_parameters(Node& n, const Scope& params) {
    if (n.kind == NodeKind::NameRef) {
        const auto* const hit = params.find_direct(n.text);
        if (hit && (!n.resolved_decl || n.resolved_decl->ast_node == hit->front()->ast_node)) {
            n.resolved_decl = hit->front();
            n.is_dependent = false;   // its type is the substituted one
        }
    }
    for (const auto& c : n.children)
        if (c) pin_parameters(*c, params);
}

namespace {

// The value of the intrinsic call `call`. A trait of a class that has no instance yet, `__is_constructible(W<T>, …)`,
// has none: the class is made then, or asked for where none can be.
NodePtr fold_trait(const Node& call, SymbolTable& st, const Scope* scope) {
    const auto fold = [&] {
        return semantics::try_fold_intrinsic_call(call, st, {}, {}, nullptr, nullptr, nullptr, nullptr,
                                                  const_cast<Scope*>(scope));
    };
    NodePtr value = fold();
    if (value || call.children.size() != 2 || !call.children[0] || call.children[0]->text.substr(0, 2) != "__"
        || !call.children[1]) return value;
    bool made = false;
    for (const auto& arg : call.children[1]->children) {
        if (!arg || tree_has_dependent_name_ref(*arg)) continue;
        NodePtr type = deep_copy(*peel_ref_cv(arg.get()));
        reduce_inferred_alias_ids(type, st);
        const Node* const named = type ? peel_ref_cv(peel_type_alias_chain(type.get(), st, scope, st.instance_registry()))
                                       : nullptr;
        if (!named || named->kind != NodeKind::TemplateId
            || class_instance_for_type(*named, st, scope, st.instance_registry())) continue;
        if (class_instance_for_layout(*named, st)) made = true;
        else (void)request_class_instance(*named, st);
    }
    return made ? fold() : nullptr;
}

// An intrinsic call that is an OPERAND of an integral constant
// expression atom (`__variant_fun_index(T, Ts...) < sizeof...(Ts)`,
// `__array_rank(T) == 2`) folds the way the whole-atom call does below
// (`try_fold_intrinsic_call`), to its literal, before the constant
// folder reads the atom — which knows no intrinsic and left such an
// atom UNDECIDED (#1152's fail-open `satisfied`). A call the folder
// leaves alone (a user function, an intrinsic with no answer yet) stays
// as it is, and the atom stays undecided as before.
void fold_intrinsic_operands_in_place(Node& n, SymbolTable& st,
                                      const Scope* scope) {
    for (auto& c : n.children) {
        if (!c) continue;
        fold_intrinsic_operands_in_place(*c, st, scope);
        if (c->kind != NodeKind::CallExpr || c->children.empty()
            || !c->children[0] || c->children[0]->kind != NodeKind::NameRef
            || c->children[0]->text.substr(0, 2) != "__") {
            continue;
        }
        NodePtr folded = fold_trait(*c, st, scope);
        if (folded && (folded->kind == NodeKind::IntegerLit
                       || folded->kind == NodeKind::BoolLit)) {
            c = std::move(folded);
        }
    }
}

bool fold_sizeof_in_place(Node& n, SymbolTable& st, const Scope* scope,
                          const SubstitutionMap& mapping,
                          const SubstitutionPackMap& packs) {
    for (auto& c : n.children) {
        if (c && !fold_sizeof_in_place(*c, st, scope, mapping, packs)) return false;
    }
    if (n.kind != NodeKind::SizeofExpr && n.kind != NodeKind::SizeofType) {
        return true;
    }
    if (n.children.size() != 1 || !n.children[0]) return true;
    if (!tree_has_dependent_name_ref(*n.children[0])) semantics::deduce_classes_in(st, *n.children[0], scope);   // `Box(T(1))`
    const Node* operand = n.children[0].get();
    NodePtr inferred;
    // Function-parameter expressions keep their declaration's dependent
    // type. Deduce that type, then apply this candidate's mapping before
    // asking the same layout authority used for explicit type operands.
    // The type is the PIN's, as in `replace_pinned_variable_sizeof`
    // (which handles the pins `substitute` drops): `scope` is the
    // checking site, where the name may find another entity or none.
    if (operand->kind == NodeKind::NameRef && operand->resolved_decl
        && operand->resolved_decl->kind == DeclKind::Variable) {
        if (NodePtr type = infer_type(*operand, st, nullptr)) {
            SubstitutionResult sub = substitute(*type, mapping, packs, st.target_info());
            if (sub.ok && sub.tree) {
                inferred = std::move(sub.tree);
                operand = inferred.get();
            }
        }
    }
    if (!inferred && !tree_has_dependent_name_ref(*operand)) {
        // The type of a call is that of a function of the name, which may not take these operands.
        const Node& expression = *ast_helpers::peel_parens(operand);
        inferred = semantics::sizeof_expression_type(*operand, st, scope);
        if (is_an_operation(expression) || (!inferred && expression.kind == NodeKind::SubscriptExpr)) {
            const long waited_before = class_requests_waited_for();
            if (!expression_well_formed(expression, st, scope)) return false;
            if (class_requests_waited_for() != waited_before) return true;   // not known yet
        }
        if (inferred) operand = inferred.get();
    }
    // `sizeof(member_t<T>)` with `template <class T> using member_t = decltype(dv<W<T>&>().f());`
    if (!inferred && (operand->kind == NodeKind::DecltypeExpr || operand->kind == NodeKind::TemplateId)
        && !tree_has_dependent_name_ref(*operand)) {
        NodePtr named = deep_copy(*operand);
        reduce_inferred_alias_ids(named, st);
        if (named && named->kind == NodeKind::DecltypeExpr) named = reduce_decltype_template_arg(*named, st, scope);
        if (named && named->kind != NodeKind::DecltypeExpr) {
            inferred = std::move(named);
            operand = inferred.get();
            if (operand->kind == NodeKind::ReferenceType && !operand->children.empty() && operand->children[0])
                operand = operand->children[0].get();
        }
    }
    // A parameter of a requires-expression around the atom has no pin.
    if (!inferred && operand->kind == NodeKind::NameRef && !operand->resolved_decl) {
        for (const Scope* p = scope; p && p->ast_node
             && p->ast_node->kind == NodeKind::RequiresExpr; p = p->parent) {
            const auto* found = p->find_direct(operand->text);
            if (!found || found->size() != 1 || !found->front()->synthesized_type) continue;
            inferred = deep_copy(*found->front()->synthesized_type);
            if (inferred->kind == NodeKind::ReferenceType && inferred->children.size() == 1
                && inferred->children[0]) inferred = std::move(inferred->children[0]);
            operand = inferred.get();
            break;
        }
    }
    // `sizeof(typename X<T>::type)`: no such member, or one a base declares.
    if (operand->kind == NodeKind::QualifiedName && !tree_has_dependent_name_ref(*operand)) {
        NamedMember found;
        if (member_is_named(*operand, MemberWanted::Any, st, scope, nullptr, &found) == Named::No)
            return false;
        const Declaration* const member = found.type;
        if (NodePtr type = type_named_by(member)) {
            inferred = std::move(type);
            operand = inferred.get();
        }
    }
    if (type_has_no_size(*operand, st, scope)) return false;
    // `sizeof(B)` with `using B = Box<T>;` of the caller, too.
    if (const Node* const named = peel_type_alias_chain(operand, st, scope, st.instance_registry());
        named && named->kind == NodeKind::TemplateId && !tree_has_dependent_name_ref(*named)) (void)request_class_instance(*named, st);
    semantics::AstLayoutRefusal refusal;
    const std::int64_t v =
        n.keyword_id == KeywordId::Alignof
            ? semantics::ast_alignof_asked(n, *operand, st, scope, &refusal)
            : semantics::ast_sizeof(*operand, st, scope, &refusal);
    if (!tree_has_dependent_name_ref(*operand)) {
        if (refusal.kind == semantics::AstLayoutRefusal::Incomplete) return false;
        if (refusal.kind == semantics::AstLayoutRefusal::Unsupported)
            st.note_constraint_layout_refusal(n.start_loc, std::move(refusal.reason), n.tu_index);
    }
    if (v < 0) return true;
    n.children.clear();
    n.kind = NodeKind::IntegerLit;
    n.int_value = v;
    // [expr.sizeof]/6, [expr.alignof]/2: a `std::size_t` — the target's
    // `size_type`, stated exactly (T2 B2: the bare literal read as an
    // `int`, so `sizeof(T) - 5 > 0` was a signed compare). The node was a
    // SizeofExpr / SizeofType: clear the payload a literal reads.
    n.ud_suffix = {};
    n.type_modifiers = 0;
    n.keyword_id = KeywordId::Invalid;
    semantics::stamp_int_literal_kind(n, st.target_info().size_type);
    return true;
}

// The declarations of the variable templates `n` uses.
void variable_templates_used(const Node& n, SymbolTable& st, const Scope* scope,
                             std::vector<const Node*>& out) {
    if (n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        const Declaration* member = semantics::template_of_named_class(n, st);
        const Node* td = member ? member->template_decl_node : template_decl_for_head(n, scope);
        const Declaration* d = td ? st.primary_for_template_decl(td) : nullptr;
        if (d && d->kind == DeclKind::Variable) out.push_back(td);
    }
    for (const auto& c : n.children) {
        if (c) variable_templates_used(*c, st, scope, out);
    }
}

// Substitute one atom, run the one-shot variable-template / value-
// alias fold over the result, and turn what comes out into a verdict.
// Returns false when nothing decisive came out, which leaves the
// caller on its own fallback path (fail-open, per the module's
// one-sided contract).
//
// `fold_head` is the TemplateId whose declaration the fold needs as
// its source: the atom itself for a `v<args>` var-template reference,
// the qualified head for a `Trait<args>::value` one.
//
// `chain_qname` allows one more hop when the fold lands on a
// `Trait<args>::value` QualifiedName (the shape a variadic
// var-template body reduces to). It is OFF for the call that already
// came from the QualifiedName branch, so a fold that makes no
// progress ends the chain instead of re-entering itself.
bool fold_atom_verdict(const Node& expr,
                        const Node& fold_head,
                        const SubstitutionMap& mapping,
                        const SubstitutionPackMap& pack_mapping,
                        SymbolTable& st, const Scope* scope,
                        bool chain_qname,
                        ConstraintResult& out) {
    SubstitutionResult sub = substitute(expr, mapping, pack_mapping, st.target_info());
    if (!sub.ok || !sub.tree) return false;
    // Wrap in a synthetic ExprStmt so `fold_variable_templates`'
    // child-walk has a parent to rewrite into; the helper mutates
    // children of its input rather than the input itself.
    Node wrapper;
    wrapper.kind = NodeKind::ExprStmt;
    wrapper.children.push_back(std::move(sub.tree));
    // A `reduce_member_alias_args_all(wrapper, st)` used to run here so
    // `Tmpl<Concrete>::alias` / alias-template args reduced before the
    // fold's structural spec matching (#494).
    // C-5 (instance-aliases.md §4): this pre-reduction was RETIRED on
    // measurement — the A9 recipe, one site at a time, 0 diffs on the
    // 1567-file unit+probe capture and 0 on the 373-file std capture
    // (`CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all --dump-tree-ir`), and
    // `[key-stat]` unmoved on the three probes. The ONE surviving
    // caller is the `reduce_member_alias_args` STEP in
    // `Compiler::run_pipeline` (compiler.cpp), which by itself
    // reproduces every capture byte for byte; without it four
    // `static_assert`s of tests/unit/tree_interp/
    // {member_alias_as_template_arg,partial_spec_alias_pack_identity}
    // fail (#494's shape), so the STEP stays.
    // #371: the wrapper holds one expression and no declaration, so
    // the plain entry point collects empty maps and folds nothing.
    // Hand it the head's own live `TemplateDecl` instead — for a
    // user-written `template<class T> constexpr bool v = …;` that is
    // the only declaration the fold needs (explicit / partial specs
    // are reached through the SymbolTable).
    std::vector<const Node*> fold_sources;
    // `T::template v<int>`: the class put in for `T` says which `v`.
    const Declaration* member = &expr == &fold_head && fold_head.children[0]
            && fold_head.children[0]->kind == NodeKind::QualifiedName
        ? semantics::template_of_named_class(*wrapper.children[0], st) : nullptr;
    if (member) {
        fold_sources.push_back(member->template_decl_node);
    } else if (const Node* td = template_decl_for_head(fold_head, scope)) {
        fold_sources.push_back(td);
    }
    if (fold_sources.empty()) {
        semantics::fold_variable_templates(wrapper, &st);
    } else {
        semantics::fold_variable_templates_in(wrapper, fold_sources, &st);
    }
    const Node* folded_root = wrapper.children.empty()
        ? nullptr : wrapper.children[0].get();
    if (!folded_root) return false;
    if (folded_root->kind == NodeKind::BoolLit) {
        const bool v = (folded_root->keyword_id == KeywordId::True);
        out = {v, v ? nullptr : &expr};
        return true;
    }
    // After folding, the result may itself be a `CallExpr` wrapping a
    // trait intrinsic. Try the intrinsic folder once more on the
    // post-var-template tree.
    if (folded_root->kind == NodeKind::CallExpr) {
        NodePtr folded = fold_trait(*folded_root, st, scope);
        if (folded && folded->kind == NodeKind::BoolLit) {
            const bool v = (folded->keyword_id == KeywordId::True);
            out = {v, v ? nullptr : &expr};
            return true;
        }
    }
    // Recurse into the folded result so an inlined var-template
    // definition that expands to a logical-op chain of intrinsics
    // (`__is_same(T, P1) || __is_same(T, P2) || …` for
    // `is_execution_policy_v<T>`) folds through the BinaryOp /
    // UnaryOp / ParenExpr branches of `evaluate_constraint`. Without
    // this recursion the chain reached `eval_concept_id`'s
    // default-satisfied fallthrough and the constraint silently
    // passed for any T.
    // #2137 — a RECURSIVE trait (`is_alt<T, U, Ts...>::value =
    // is_alt<T, Ts...>::value`) folds one step to ANOTHER
    // `Trait<args>::value`. The chain used to stop there (the
    // QualifiedName branch passes `chain_qname = false` so a fold that
    // makes no progress cannot re-enter itself), leaving the atom
    // unfolded — and the fail-open default answered "satisfied" for
    // `is_alt<short, int, long>`. Progress is now the test instead of
    // the hop count: a folded QualifiedName that differs from the atom
    // it came from is evaluated again, under a depth bound
    // (`kMaxTraitChain` — far beyond any real trait recursion; past it
    // the atom stays UNDECIDED, never a guessed value).
    static thread_local int trait_chain_depth = 0;
    constexpr int kMaxTraitChain = 256;
    const bool qname_progress =
        folded_root->kind == NodeKind::QualifiedName
        && trait_chain_depth < kMaxTraitChain
        && (chain_qname || !nodes_equivalent(*folded_root, expr));
    // `ns<T>::value` whose value is a concept-id, `v<T>` that is `w<T>`: another template is asked.
    const bool template_progress =
        folded_root->kind == NodeKind::TemplateId && trait_chain_depth < kMaxTraitChain
        && !folded_root->children.empty() && folded_root->children[0]
        && !(expr.kind == NodeKind::TemplateId && !expr.children.empty() && expr.children[0]
             && nodes_equivalent(*folded_root->children[0], *expr.children[0]));
    if (folded_root->kind == NodeKind::BinaryOp
        || folded_root->kind == NodeKind::UnaryOp
        || folded_root->kind == NodeKind::ParenExpr
        || folded_root->kind == NodeKind::CastExpr      // `(bool)Trait<args>::value`
        || folded_root->kind == NodeKind::TernaryExpr
        || qname_progress || template_progress) {
        // The folded body's leaf NameRefs already had the
        // outer-template-param substitution applied (it ran BEFORE
        // fold_variable_templates), so pass empty mappings here —
        // the body has no remaining dependent names that the outer
        // mapping would resolve.
        SubstitutionMap empty;
        SubstitutionPackMap empty_packs;
        ++trait_chain_depth;
        ConstraintResult cr =
            evaluate_constraint(*folded_root, empty, empty_packs, st, scope);
        --trait_chain_depth;
        out = cr.satisfied ? ConstraintResult{true, nullptr, cr.undecided}
                            : ConstraintResult{false, &expr, cr.undecided};
        return true;
    }
    return false;
}

}  // namespace

// Contract in constraint.h.
void read_constants_of_specializations(Node& tree, SymbolTable& st, const Scope* scope) {
    std::vector<const Node*> used;
    variable_templates_used(tree, st, scope, used);
    if (!used.empty()) semantics::fold_variable_templates_in(tree, used, &st);
    inline_static_member_constants(tree, st, scope, 0);
    fold_intrinsic_operands_in_place(tree, st, scope);
}

ClassMembers class_member_lookup(const Declaration& cls, const Node& name, SymbolTable& st) {
    ClassMembers out;
    struct Reached { const Declaration* cls; bool by_public_bases; };
    std::vector<Reached> level{{&cls, true}};
    for (int depth = 0; !out.found && !level.empty() && depth < 32; ++depth) {
        std::vector<Reached> next;
        for (const auto& [c, open] : level) {
            const Scope* const members = c == &cls ? members_scope(c) : class_body(c);
            if (!members) { out.unknown = true; continue; }
            // `D::B` is the base `B` itself ([class.pre]/2), of which no declaration tells here: under this name
            // its constructors and its destructor are filed.
            const bool own_name = c != &cls && !name.text.empty()
                && name.text == std::string_view(c->name).substr(0, c->name.find('<'));
            if (own_name) out.unknown = true;
            const auto* found = own_name ? nullptr : members->find_direct(
                conversion_function_member_key(members, name, st.target_info()));
            if (found && !found->empty()) {
                if (out.found && out.holder != c) continue;
                out.behind_private_base = !open && (!out.found || out.behind_private_base);
                out.found = found;
                out.holder = c;
                continue;
            }
            if (c->ast_node)
                for (const auto& b : c->ast_node->children)
                    if (b && b->kind == NodeKind::BaseSpecList
                        && b->children.size() != c->bases.size()) out.unknown = true;
            const auto bases = concrete_member_bases(c, st, st.instance_registry());
            const auto facts = semantics::base_specifier_facts(c);
            for (std::size_t i = 0; i < bases.size(); ++i)
                next.push_back({bases[i], open && (i >= facts.size() || facts[i].is_public)});
        }
        level = std::move(next);
    }
    return out;
}

bool class_member_provably_inaccessible(const Declaration& naming, const ClassMembers& members,
                                        const Declaration& d, const Scope* from) {
    // The answer belongs to the place that asks; it is not kept for the concept.
    if (d.access != Declaration::Access::Public || members.behind_private_base) note_cut_evaluation();
    return from && members.holder
        && (member_provably_inaccessible(naming, *members.holder, d, from, members.through_object)
            || (members.behind_private_base && context_is_unprivileged(naming, from)));
}

// `private` and `protected` are written neither in the class `d` nor in a base or a specialization
// of it: every name looked up in it is accessible.
static bool has_only_public_members(const Declaration* d, SymbolTable& st, int depth) {
    if (depth > 8 || !d || d->kind != DeclKind::Type || !d->ast_node || d->ast_node->kind != NodeKind::ClassDecl
        || d->ast_node->keyword_id == KeywordId::Class) return false;
    const auto public_base = [&](const Node& spec) {
        if (spec.keyword_id == KeywordId::Private || spec.keyword_id == KeywordId::Protected
            || spec.children.empty() || !spec.children[0]) return false;
        return has_only_public_members(declaration_named(*spec.children[0]), st, depth + 1);
    };
    bool body = false;
    for (const NodePtr& c : d->ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec && !public_base(*c)) return false;
        if (c->kind == NodeKind::BaseSpecList
            && !std::all_of(c->children.begin(), c->children.end(), [&](const NodePtr& b) {
                   return b && b->kind == NodeKind::BaseSpec && public_base(*b); })) return false;
        if (c->kind != NodeKind::ClassBody) continue;
        body = true;
        if (std::any_of(c->children.begin(), c->children.end(), [](const NodePtr& m) {
                return m && m->kind == NodeKind::AccessSpec && m->keyword_id != KeywordId::Public; })) return false;
    }
    if (!body) return false;
    const auto& others = st.specializations_of(d);
    return std::all_of(others.begin(), others.end(), [&](const Declaration* s) {
        return s == d || has_only_public_members(s, st, depth + 1);
    });
}

// No class of the program declares or inherits a member of such a name that is not public: the
// class before the `::` need not be found, which may ask for an instance.
static bool may_name_an_inaccessible_member(const Node& name, const SymbolTable& st) {
    if (name.kind != NodeKind::QualifiedName) return true;
    for (std::size_t i = 1; i < name.children.size(); ++i) {
        const Node* leaf = name.children[i].get();
        if (leaf && leaf->kind == NodeKind::TemplateId && !leaf->children.empty()) leaf = leaf->children[0].get();
        if (leaf && leaf->kind == NodeKind::NameRef && st.may_be_inaccessible(leaf->text)) return true;
    }
    return false;
}

bool names_a_public_member(const Node& name, SymbolTable& st) {
    return name.kind == NodeKind::QualifiedName && name.children.size() == 2 && name.children[0]
        && has_only_public_members(declaration_named(*name.children[0]), st, 0);
}

bool qualified_name_provably_inaccessible(const Node& name, SymbolTable& st, const Scope* scope,
                                          const Scope* from) {
    if (!from || !may_name_an_inaccessible_member(name, st) || names_a_public_member(name, st)) return false;
    if (name.kind == NodeKind::TemplateId)
        return !name.children.empty() && name.children[0]
            && qualified_name_provably_inaccessible(*name.children[0], st, scope, from);
    if (name.kind != NodeKind::QualifiedName || name.children.size() < 2
        || tree_has_dependent_name_ref(name)) return false;
    bool known = true;
    if (const NodePtr bound = bound_to_global_scope(name, st, known))
        return qualified_name_provably_inaccessible(*bound, st, scope, from);
    if (!known) return false;
    const Declaration* before = nullptr;   // the namespace or class the components so far name
    for (std::size_t i = 1; i < name.children.size(); ++i) {
        NodePtr owned;
        const Node* prefix = name.children[0].get();
        if (i > 1) {
            owned = std::make_unique<Node>();
            owned->kind = NodeKind::QualifiedName;
            for (std::size_t k = 0; k < i; ++k) owned->children.push_back(deep_copy(*name.children[k]));
            Node& last = *owned->children.back();
            if (before && !last.resolved_decl && last.kind == NodeKind::NameRef) {
                const auto* const found = before->kind != DeclKind::Namespace
                    ? class_member_lookup(*before, last, st).found
                    : before->introduced_scope ? before->introduced_scope->find_direct(last.text) : nullptr;
                if (found && found->size() == 1) last.resolved_decl = found->front();
            }
            owned->resolved_decl = last.resolved_decl;
            prefix = owned.get();
        }
        if (!prefix) return false;
        if (prefix->resolved_decl && prefix->resolved_decl->kind == DeclKind::Namespace) {
            before = prefix->resolved_decl;
            continue;
        }
        const Declaration* const cls = class_for_access(*prefix, st, scope);
        if (!cls) return false;
        const Node* leaf = name.children[i].get();
        if (leaf && leaf->kind == NodeKind::TemplateId && !leaf->children.empty())
            leaf = leaf->children[0].get();
        // `S::S` names the constructor or the class itself. A name that came with a template
        // argument, `PP::Def` in `Def::type` of `T::type`, was judged where it is written.
        if (leaf && !name.children[i]->replaces_template_param && leaf->kind == NodeKind::NameRef && !leaf->text.empty() && leaf->text != cls->name
            && all_provably_inaccessible(*cls, *leaf, st, from, /*through_object=*/false)) return true;
        before = cls;
    }
    return false;
}

namespace {
template <class... Values>
void append_values(std::string& out, const Values&... values) {
    char bytes[(sizeof(Values) + ...)];   // one append: a key has some fifty values for each node
    std::size_t at = 0;
    ((std::memcpy(bytes + at, &values, sizeof values), at += sizeof values), ...);
    out.append(bytes, sizeof bytes);
}
}  // namespace

// See constraint.h.
void append_exact(const Node& n, std::string& out) {
    std::uint64_t flags = 0;
    for (const bool flag : {n.is_dependent, n.is_global_qualified, n.constant_evaluated, n.in_instance, n.ambig_rel_chain, n.is_pack,
                            n.paren_decl_ambiguous, n.call_arguments, n.is_noexcept, n.is_volatile_method,
                            n.is_destructor_name, n.is_rewritten_eq, n.is_builtin_addressof, n.is_rewritten_spaceship,
                            n.is_reversed_operands, n.is_default_filled_arg, n.pack_length_mismatch,
                            n.is_field_callable_pin, n.is_init_assign, n.is_named_assign, n.volatile_receiver_unviable,
                            n.is_adl_only, n.is_adl_suppressed, n.is_elaborated_type, n.after_typename,
                            n.unqualified_lookup_bound_at_definition, n.replaces_template_param,
                            n.call_proven_unviable, n.unviable_needs_use_proof, n.operator_proven_ambiguous,
                            n.captured_const_added, n.literal_magnitude_overflow, n.is_parameter_pack_ref,
                            n.declaration_continues, n.is_tuple_like_binding, n.has_alignment_spec,
                            n.unmodelled_layout_attribute, n.gnu_packed, n.is_defaulted, n.is_deleted, n.is_final,
                            n.is_pure_virtual, n.ends_spilled_local, n.is_out_of_line_static_def,
                            n.iife_return_per_specialization, n.is_explicit_class_instantiation,
                            n.is_concrete_member_specialization, n.is_linkage_spec, n.is_c_linkage_spec})
        flags = flags * 2 + flag;
    append_values(out, n.kind, n.start_loc.offset, n.start_loc.line, n.start_loc.column, n.end_loc.offset, n.tu_order,
                  n.tu_index, n.lambda_pointer_conversion, n.float_wide ? 1 : 0, n.deleted_reason.size(),
                  n.keyword_id, n.punct_id, n.made_comparison, n.comparison_source, n.int_value, n.float_value, n.type_modifiers, n.int_literal_form,
                  n.resolved_decl, n.requires_definition_scope, n.ordinary_lookup_scope, n.decltype_definition_scope,
                  n.rewritten_zero_cmp, n.excess_template_args_accepted, n.arrow_chain_error, n.captured_as,
                  n.text.size(), n.ud_suffix.size(), n.children.size(), flags);
    if (n.float_wide) {
        append_values(out, n.float_ext(), n.float_ext_sig(), n.float_ext_sig_hi(), n.float_ext_se(), n.float_spelling().size());
        out += n.float_spelling();
    }
    // Most of these are empty, and nearly every node has a short name or none.
    for (const std::string_view text : {n.deleted_reason, n.text, n.ud_suffix})
        if (!text.empty()) out += text;
    for (const NodePtr& c : n.children) {
        out += c ? '(' : ')';
        if (c) append_exact(*c, out);
    }
}

// See constraint.h.
bool kept_refusal(const Node& template_decl, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                  SymbolTable& st, const Scope* scope, const std::function<bool()>& judge) {
    const std::string key = satisfaction_key(address(&template_decl) + ':' + std::to_string(template_decl.serial) + ':'
                                                 + address(current_substitution_scope()), mapping, packs, scope);
    if (key.empty()) return judge();
    const auto instances = [&] { return st.instance_registry() ? st.instance_registry()->entries().size() : 0; };
    const std::size_t before = instances();
    const long cuts = g_cut_evaluations, waits = class_requests_waited_for(), guesses = undecided_alias_pick_count(),
        nameless = nameless_requests();
    auto& kept = satisfaction_cache(st).refusals;
    const auto hit = kept.find(key);
    if (hit != kept.end() && ((hit->second.refused && !hit->second.waits) || hit->second.instances == before)) {
        const SatisfactionCache::KeptRefusal answer = hit->second;
        static bool checking = false;   // the second judgement takes the kept answers inside it as they are
        if (semantics::fold_maps_checked() && !checking) {
            checking = true;
            const bool now = judge();
            checking = false;
            if (now != answer.refused && cuts == g_cut_evaluations && guesses == undecided_alias_pick_count()
                && (answer.waits || waits == class_requests_waited_for())) {
                std::fprintf(stderr, "cpplet: CPPLET_DBG_FOLD_MAPS: the kept refusal %d of a template at %u:%u is stale\n",
                             answer.refused, template_decl.start_loc.line, template_decl.start_loc.column);
                std::abort();
            }
        }
        if (answer.waits && waits == class_requests_waited_for()) note_class_request_waited_for();
        return answer.refused;
    }
    const bool refused = judge();
    if (cuts == g_cut_evaluations && guesses == undecided_alias_pick_count() && nameless == nameless_requests()
        && before == instances())
        satisfaction_cache(st).refusals[key] = {refused, waits != class_requests_waited_for(), before};
    return refused;
}

bool expression_well_formed(const Node& expr, SymbolTable& st,
                             const Scope* scope, const Node* param_list,
                             const Scope* access_scope) {
    const auto ask = [&](const Node& question) {
        const SubstitutionMap none;
        const SubstitutionPackMap no_packs;
        return kept_satisfaction(
            satisfaction_key(address(&question) + ':' + std::to_string(question.serial) + ':' + address(scope) + ':'
                                 + address(current_substitution_scope()), none, no_packs, scope),
            question, none, no_packs, st, scope, [&] {
                // Whoever counts the classes that a question waits for counts them each time.
                const long asked = class_requests_waited_for();
                ConstraintResult verdict = eval_requires_expr(question, none, no_packs, st, scope);
                verdict.undecided = verdict.undecided || class_requests_waited_for() != asked;
                return verdict;
            }).satisfied;
    };
    // Reuse the requires-expression walker instead of growing a second
    // copy of the member-existence rules: wrap `expr` in a synthetic
    // `RequiresExpr([ParenGroup(ParamList)], Block(ExprStmt(expr)))` —
    // the simple-requirement shape — and evaluate it with EMPTY maps.
    // The caller has already substituted, so the walker's own
    // `substitute` pass is an identity deep-copy and only its
    // well-formedness verdict carries; the optional ParenGroup head
    // is the shape `synthesise_req_param_scope` reads to bind the
    // named parameters for `infer_type`.
    // The candidates of one operator ask the same expression again and again: it has one node, and
    // so one verdict and one scope for its parameters.
    std::string key = address(access_scope) + '|';
    append_exact(expr, key);
    if (param_list && param_list->kind == NodeKind::ParamList) append_exact(*param_list, key);
    std::unique_ptr<Node>& kept = satisfaction_cache(st).questions[std::move(key)];
    if (kept) return ask(*kept);
    auto made = std::make_unique<Node>();
    Node& re = *made;
    re.kind = NodeKind::RequiresExpr;
    re.requires_definition_scope = access_scope;
    if (param_list && param_list->kind == NodeKind::ParamList) {
        NodePtr head = std::make_unique<Node>();
        head->kind = NodeKind::ParenGroup;
        head->children.push_back(deep_copy(*param_list));
        re.children.push_back(std::move(head));
    }
    NodePtr block = std::make_unique<Node>();
    block->kind = NodeKind::Block;
    NodePtr stmt = std::make_unique<Node>();
    stmt->kind = NodeKind::ExprStmt;
    stmt->children.push_back(deep_copy(expr));
    block->children.push_back(std::move(stmt));
    re.children.push_back(std::move(block));
    kept = std::move(made);
    return ask(re);
}

bool member_is_refused(const Node& member, SymbolTable& st) {
    const Node* clause = nullptr;
    for (const NodePtr& c : member.children)
        if (c && c->kind == NodeKind::RequiresClause && !c->children.empty()) clause = c->children[0].get();
    if (!clause) return false;
    static std::unordered_map<std::uint64_t, bool> decided;
    if (const auto it = decided.find(clause->serial); it != decided.end()) return it->second;
    const Scope* const scope = st.scope_for(&member);
    if (!scope || scope_inside_template(scope) || tree_has_dependent_name_ref(*clause)) return false;
    const SubstitutionContext written_in(scope);
    const DecltypeAnswersKept one_question;
    const long asked = class_requests_waited_for();
    const ConstraintResult answer = evaluate_constraint(*clause, {}, {}, st, scope);
    if (answer.undecided || class_requests_waited_for() != asked) return false;
    return decided[clause->serial] = !answer.satisfied;
}

bool is_concept_id_node(const Node& tid, const Scope* scope) {
    if (tid.kind != NodeKind::TemplateId) return false;
    if (tid.children.empty()) return false;
    return lookup_concept(*tid.children[0], scope) != nullptr;
}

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
        // `TemplateParam` reference is genuinely dependent. Fall back
        // to the flag for pre-resolution scans.
        if (n.resolved_decl) {
            return n.resolved_decl->kind == DeclKind::TemplateParam;
        }
        if (n.is_dependent) return true;
    }
    // In `decltype(with([](auto z) { return static_cast<decltype(z)*>(nullptr); }))`, one type outside of templates, the names that are
    // made from `z` are dependent for the body of the lambda alone.
    static thread_local bool in_decltype = false;
    if (n.kind == NodeKind::LambdaExpr && in_decltype && semantics::is_generic_lambda(n)) return false;
    const bool enters = n.kind == NodeKind::DecltypeExpr && !n.is_dependent && !in_decltype;
    if (enters) in_decltype = true;
    bool found = false;
    for (const auto& c : n.children)
        if (c && (found = tree_has_dependent_name_ref(*c))) break;
    if (enters) in_decltype = false;
    return found;
}

const Declaration* resolve_concept_id_decl(const Node& tid,
                                            SymbolTable& st,
                                            const Scope* scope) {
    if (tid.kind != NodeKind::TemplateId) return nullptr;
    if (tid.children.empty() || !tid.children[0]) return nullptr;
    const Node& head = *tid.children[0];
    // 1/2 — pinned head, or a QualifiedName head's pinned leaf. The
    // resolver pins these whenever it could see the concept.
    if (head.resolved_decl
        && head.resolved_decl->kind == DeclKind::Concept) {
        return head.resolved_decl;
    }
    if (head.kind == NodeKind::QualifiedName
        && !head.children.empty()
        && head.children.back()
        && head.children.back()->resolved_decl
        && head.children.back()->resolved_decl->kind == DeclKind::Concept) {
        return head.children.back()->resolved_decl;
    }
    // 3 — full lookup over the spelled name path. Covers the qualified
    // spelling (`__detail::__has_max_size`) that the scope walk below
    // cannot reach, and an unqualified head the resolver never pinned.
    std::vector<std::string_view> path;
    if (head.kind == NodeKind::NameRef) {
        path.push_back(head.text);
    } else if (head.kind == NodeKind::QualifiedName) {
        for (const auto& c : head.children) {
            if (!c || c->kind != NodeKind::NameRef) { path.clear(); break; }
            path.push_back(c->text);
        }
    }
    if (!path.empty()) {
        LookupRequest req;
        req.path = std::move(path);
        req.from_scope = scope ? const_cast<Scope*>(scope)
                               : &st.root();
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (res.found_any() && !res.is_ambiguous) {
            for (const Declaration* d : res.candidates) {
                if (d->kind == DeclKind::Concept) return d;
            }
        }
    }
    // 4 — the plain enclosing-scope walk `lookup_concept` performs on
    // its own, so this helper is never weaker than the evaluator it
    // feeds.
    return lookup_concept(head, scope);
}

bool has_untyped_decltype(const Node& type, SymbolTable& st, const Scope* scope, int depth) {
    const bool name = type.kind == NodeKind::NameRef || type.kind == NodeKind::QualifiedName;
    const Node* const named = name && depth < 16 ? peel_type_alias_chain(&type, st, scope, st.instance_registry()) : nullptr;
    const Node& t = named ? *named : type;
    if (t.kind == NodeKind::DecltypeExpr) return !infer_decltype_type(t, st, scope, st.instance_registry());
    // `iterator_t<V>` is a `decltype` of its parameter, which has a type for `V` only.
    if (t.kind == NodeKind::TemplateId && depth < 16 && template_id_names_alias_template(t))
        if (const NodePtr reduced = try_reduce_alias_template_id(t, st))
            return has_untyped_decltype(*reduced, st, scope, depth + 1);
    return std::any_of(t.children.begin(), t.children.end(), [&](const NodePtr& c) {
        return c && !(t.kind == NodeKind::QualifiedName && c->kind == NodeKind::NameRef)
            && has_untyped_decltype(*c, st, scope, depth + 1); });
}

bool evaluate_concept_id_to_bool(const Node& tid,
                                  SymbolTable& st,
                                  const Scope* scope,
                                  bool& out) {
    const Declaration* cd = resolve_concept_id_decl(tid, st, scope);
    if (!cd) return false;
    // `std::reverse_iterator i(e);`: a later round gives `decltype(i)` its arguments.
    if (semantics::mentions_pending_ctad_decltype(tid)) return false;
    const SubstitutionContext written_in(scope);
    // Pin the resolved concept on the head so the `lookup_concept`
    // call inside `eval_concept_id` takes its fast path — without the
    // pin a qualified head resolves to nothing there and the whole
    // constraint falls open to `satisfied = true`. Restore after: the
    // AST isn't ours to mutate permanently.
    Node* head = const_cast<Node*>(tid.children[0].get());
    const Declaration* saved = head->resolved_decl;
    Node* leaf = nullptr;
    const Declaration* leaf_saved = nullptr;
    head->resolved_decl = cd;
    if (head->kind == NodeKind::QualifiedName && !head->children.empty()) {
        leaf = head->children.back().get();
        if (leaf) {
            leaf_saved = leaf->resolved_decl;
            leaf->resolved_decl = cd;
        }
    }
    SubstitutionMap empty_m;
    SubstitutionPackMap empty_p;
    ConstraintResult cr =
        evaluate_constraint(tid, empty_m, empty_p, st, scope);
    head->resolved_decl = saved;
    if (leaf) leaf->resolved_decl = leaf_saved;
    // A concept-id used as a value needs a computed boolean. An
    // unresolved constraint must not discard an if-constexpr branch.
    if (cr.undecided) return false;
    out = cr.satisfied;
    return true;
}

namespace {
// #1152 — `&&` / `||` keep their historical fail-open `satisfied`
// (short-circuit on the first operand's `satisfied`) and add the
// Kleene `undecided` bit: a DECIDED false conjunct / true disjunct
// decides the whole whichever side it is on; otherwise any undecided
// operand leaves the whole undecided. The right operand is evaluated
// past the short-circuit only when the left one is undecided — there
// is nothing else it can change. Shared by a written `l && r` / `l ||
// r` and by the head-then-trailing conjunction of a declaration's
// associated constraints (#2715), so the two cannot drift.
ConstraintResult kleene_logical(const Node& lhs, const Node& rhs, bool is_and,
                                const SubstitutionMap& mapping,
                                const SubstitutionPackMap& pack_mapping,
                                SymbolTable& st, const Scope* scope) {
    auto l = evaluate_constraint(lhs, mapping, pack_mapping, st, scope);
    const bool decisive = is_and ? false : true;
    if (!l.undecided && l.satisfied == decisive) return l;
    auto r = evaluate_constraint(rhs, mapping, pack_mapping, st, scope);
    if (!l.undecided) return r;            // l is the neutral value
    if (!r.undecided && r.satisfied == decisive) return r;
    // l undecided, r neutral or undecided: the historical
    // `satisfied` (short-circuit on l's fail-open value).
    ConstraintResult out = (l.satisfied == decisive) ? l : r;
    out.undecided = true;
    return out;
}

// #2946 — [temp.constr.atomic]/3: an atomic constraint that CALLS a
// constexpr function is satisfied only if the call, evaluated as a
// constant expression, is `true` — `requires (no())` with `no()`
// returning false, `requires (four<T>())`. The semantic phase has no
// statement interpreter (the backend fold that answers `static_assert(
// no())` runs after lowering), so this answers the shape the constant
// folder already evaluates for a plain call (fold_constants.cpp, the
// CallExpr arm): a constexpr / consteval function of NO parameters,
// declared `bool` ([temp.constr.atomic]/3: no conversion), whose body
// is ONE `return E;`. E — with the call's explicit template arguments
// substituted for a function template's parameters, all of them
// written — is evaluated as the atom itself. A function overloaded on
// its name, a template argument left to a default or a pack, and any
// other body stay UNDECIDED, as every call atom was before. `call` is
// the SUBSTITUTED call. False when nothing was decided.
bool constexpr_call_atom_verdict(const Node& call, const Node& atom,
                                 SymbolTable& st, ConstraintResult& out) {
    static thread_local int depth = 0;
    if (depth >= 16) return false;   // `constexpr bool f() { return f(); }`
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2
        || !call.children[0] || !call.children[1]
        || call.children[1]->kind != NodeKind::ArgList
        || !call.children[1]->children.empty()) {
        return false;
    }
    const Node* callee = call.children[0].get();
    const Node* explicit_args = nullptr;
    if (callee->kind == NodeKind::TemplateId) {
        if (callee->children.size() < 2 || !callee->children[0]
            || !callee->children[1]
            || callee->children[1]->kind != NodeKind::TemplateArgList) {
            return false;
        }
        explicit_args = callee->children[1].get();
        callee = callee->children[0].get();
    }
    const Declaration* d = callee->resolved_decl;
    if (!d && callee->kind == NodeKind::QualifiedName
        && !callee->children.empty() && callee->children.back()) {
        d = callee->children.back()->resolved_decl;
    }
    if (!d || d->kind != DeclKind::Function
        || (!d->is_constexpr && !d->is_consteval) || !d->owning_scope) {
        return false;
    }
    // One declaration of that name — no overload set to pick from.
    const auto* same_name = d->owning_scope->find_direct(d->name);
    if (!same_name || same_name->size() != 1) return false;
    const Node* fn = d->ast_node;
    SubstitutionMap mapping;
    if (d->is_template) {
        const Node* td = d->template_decl_node;
        if (!td || !explicit_args || td->children.empty()
            || !td->children[0]
            || td->children[0]->kind != NodeKind::TemplateParamList) {
            return false;
        }
        const Node& params = *td->children[0];
        if (params.children.size() != explicit_args->children.size()) {
            return false;
        }
        for (std::size_t i = 0; i < params.children.size(); ++i) {
            const Node* p = params.children[i].get();
            const Node* name = p ? ast_helpers::template_param_name_node(*p)
                                 : nullptr;
            if (!p || p->is_pack || !name || !explicit_args->children[i]) {
                return false;
            }
            mapping[name->text] = explicit_args->children[i].get();
        }
        fn = template_wrapped_decl(*td);
    } else if (explicit_args) {
        return false;
    }
    if (!fn || fn->kind != NodeKind::FuncDef || fn->children.empty()
        || !fn->children[0] || fn->children[0]->kind != NodeKind::BuiltinType
        || fn->children[0]->keyword_id != KeywordId::Bool) {
        return false;
    }
    const Node* params = nullptr;
    const Node* body = nullptr;
    for (const auto& c : fn->children) {
        if (c && c->kind == NodeKind::ParamList) params = c.get();
        if (c && c->kind == NodeKind::Block) body = c.get();
    }
    if (!params || !params->children.empty() || !body
        || body->children.size() != 1 || !body->children[0]
        || body->children[0]->kind != NodeKind::ReturnStmt
        || body->children[0]->children.size() != 1
        || !body->children[0]->children[0]) {
        return false;
    }
    const Scope* body_scope = st.scope_for(body);
    if (!body_scope) body_scope = d->owning_scope;
    ++depth;
    const ConstraintResult r = evaluate_constraint(
        *body->children[0]->children[0], mapping, {}, st, body_scope);
    --depth;
    if (r.undecided) return false;
    out = {r.satisfied, r.satisfied ? nullptr : &atom};
    return true;
}
}  // namespace

void clear_satisfaction_cache() {
    satisfaction_cache() = SatisfactionCache{};
}

void note_cut_evaluation() {
    ++g_cut_evaluations;
}
long cut_evaluation_count() { return g_cut_evaluations; }

namespace {
// The bare name in the call `e`, `limit` of `limit()` and `limit<T>()`.
const Node* callee_name(const Node& e) {
    const Node* name = e.kind == NodeKind::CallExpr && !e.children.empty() ? e.children[0].get() : nullptr;
    if (name && name->kind == NodeKind::TemplateId && !name->children.empty()) name = name->children[0].get();
    return name && name->kind == NodeKind::NameRef ? name : nullptr;
}
// The class whose static member functions alone the bare name in the call `e` finds from `in`, null when there is none:
// `limit()` in `struct S { static constexpr int limit(); template <class T> requires (sizeof(T) <= limit()) void f(T); }`.
const Scope* class_of_called_static(const Node& e, const Scope* in, SymbolTable& st) {
    const Node* const name = callee_name(e);
    if (!name || name->text.rfind("__", 0) == 0) return nullptr;
    for (const Scope* s = in; s; s = s->parent) {
        const auto* found = s->find_direct(name->text);
        if (s->kind == ScopeKind::Class) {
            if (!s->owning_decl || s->owning_decl->is_template) return nullptr;
            const ClassMembers members = class_member_lookup(*s->owning_decl, *name, st);
            if (members.unknown) return nullptr;
            found = members.found;
        }
        if (!found || found->empty()) continue;
        return s->kind == ScopeKind::Class
            && std::all_of(found->begin(), found->end(), [](const Declaration* d) {
                   return d && d->kind == DeclKind::Function && d->is_static_member; }) ? s : nullptr;
    }
    return nullptr;
}
// Puts the names of what is around `d` before the path `path_node`, `::n::Outer`; false when that is a function. With
// `to_instance` it begins with the innermost class template instance around, `Outer<int>`, which its declaration names.
bool name_from_the_root(Node& path_node, const Declaration& d, const Node& at, bool to_instance = false) {
    std::vector<NodePtr> around;
    const Scope* s = d.owning_scope;
    for (; s && s->kind != ScopeKind::Global; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams || (s->kind == ScopeKind::Namespace && s->is_unnamed_namespace)) continue;
        if (s->kind == ScopeKind::Class && s->owning_decl) {
            around.push_back(named_class(*s->owning_decl, at));
            if (!to_instance || around.back()->kind != NodeKind::TemplateId) continue;
            for (NodePtr& name : around) path_node.children.insert(path_node.children.begin(), std::move(name));
            return true;
        }
        if (s->kind != ScopeKind::Namespace || s->name.empty()) return false;
        NodePtr name = std::make_unique<Node>();
        name->kind = NodeKind::NameRef;
        name->start_loc = at.start_loc;
        name->end_loc = at.end_loc;
        name->tu_index = at.tu_index;
        name->text = s->name;
        around.push_back(std::move(name));
    }
    if (!s) return false;
    path_node.is_global_qualified = true;
    for (NodePtr& name : around) path_node.children.insert(path_node.children.begin(), std::move(name));
    return true;
}
// `Limits::size()` in a namespace: the class or namespace, not a global one, that the name of a called function begins with.
const Declaration* head_of_called_path(const Node& e, const Scope* in, SymbolTable& st) {
    const Node* path = e.kind == NodeKind::CallExpr && !e.children.empty() ? e.children[0].get() : nullptr;
    if (path && path->kind == NodeKind::TemplateId && !path->children.empty()) path = path->children[0].get();
    if (!path || path->kind != NodeKind::QualifiedName || path->is_global_qualified || path->children.size() < 2
        || !path->children[0] || path->children[0]->kind != NodeKind::NameRef || path->children[0]->is_dependent) return nullptr;
    LookupRequest request;
    request.path = {path->children[0]->text};
    request.from_scope = const_cast<Scope*>(in);
    request.kind = LookupKind::Ordinary;
    const LookupResult found = lookup(st, request);
    const Declaration* const d = !found.is_ambiguous && found.candidates.size() == 1 ? found.candidates[0] : nullptr;
    if (!d || d->is_template || !d->owning_scope || d->owning_scope->kind == ScopeKind::Global || d->name != path->children[0]->text
        || (d->kind != DeclKind::Namespace
            && !(d->kind == DeclKind::Type && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl))) return nullptr;
    Node trial;
    return name_from_the_root(trial, *d, e) ? d : nullptr;
}
bool calls_own_static(const Node& e, const Scope* in, SymbolTable& st) {
    return e.kind != NodeKind::RequiresExpr
        && (class_of_called_static(e, in, st) || head_of_called_path(e, in, st)
            || std::any_of(e.children.begin(), e.children.end(),
                           [&](const NodePtr& c) { return c && calls_own_static(*c, in, st); }));
}
// `::n::S::limit()` for each such call: an expression is evaluated where the member is asked for, and there `limit` is no name.
void qualify_own_statics(Node& e, const Scope* in, SymbolTable& st, const RequirementScopes* requirement) {
    if (e.kind == NodeKind::RequiresExpr) return;
    const Node* const called = requirement && e.kind == NodeKind::CallExpr ? callee_name(e) : nullptr;
    const bool hidden = called && requirement->declare(called->text);
    if (hidden && called->resolved_decl && called->resolved_decl->name == called->text && called->resolved_decl->owning_scope
        && called->resolved_decl->owning_scope->kind == ScopeKind::Class) {   // so was it bound in the pattern
        Node& name = e.children[0]->kind == NodeKind::TemplateId ? *e.children[0]->children[0] : *e.children[0];
        name.resolved_decl = nullptr;
        e.resolved_decl = nullptr;
    }
    if (const Scope* const cls = hidden ? nullptr : class_of_called_static(e, in, st)) {
        // `S::fits<T>()` is the template `S::fits` with its arguments.
        NodePtr& name = e.children[0]->kind == NodeKind::TemplateId ? e.children[0]->children[0] : e.children[0];
        NodePtr path = std::make_unique<Node>();
        path->kind = NodeKind::QualifiedName;
        path->start_loc = name->start_loc;
        path->end_loc = name->end_loc;
        path->tu_index = name->tu_index;
        path->children.push_back(named_class(*cls->owning_decl, *name));
        path->children.push_back(std::move(name));
        // An id is resolved; a requirement looks for it once more, by its name.
        const Scope* const around = cls->owning_decl->owning_scope;
        if (path->children[0]->kind == NodeKind::NameRef || (requirement && around && around->kind == ScopeKind::Namespace))
            name_from_the_root(*path, *cls->owning_decl, *path->children.back(), !requirement);
        name = std::move(path);
    } else if (const Declaration* const head = hidden ? nullptr : head_of_called_path(e, in, st)) {
        Node& path = e.children[0]->kind == NodeKind::TemplateId ? *e.children[0]->children[0] : *e.children[0];
        name_from_the_root(path, *head, *path.children[0]);
    }
    for (const auto& c : e.children)
        if (c) qualify_own_statics(*c, in, st, requirement);
}

ConstraintResult judge_associated_constraints(const AssociatedConstraints& c, const SubstitutionMap& mapping,
                                              const SubstitutionPackMap& pack_mapping, SymbolTable& st, const Scope* scope) {
    if (const Scope* const in = current_substitution_scope();
        in && ((c.head && calls_own_static(*c.head, in, st)) || (c.trailing && calls_own_static(*c.trailing, in, st)))) {
        const NodePtr head = c.head ? deep_copy(*c.head) : nullptr, trailing = c.trailing ? deep_copy(*c.trailing) : nullptr;
        if (head) qualify_own_statics(*head, in, st);
        if (trailing) qualify_own_statics(*trailing, in, st);
        ConstraintResult r = judge_associated_constraints({head.get(), trailing.get()}, mapping, pack_mapping, st, scope);
        if (r.failed_at) r.failed_at = c.first();
        return r;
    }
    if (c.head && c.trailing)
        return kleene_logical(*c.head, *c.trailing, /*is_and=*/true,
                              mapping, pack_mapping, st, scope);
    if (const Node* only = c.first())
        return evaluate_constraint(*only, mapping, pack_mapping, st, scope);
    return {true, nullptr, false};
}
}  // namespace

namespace {
// The arguments with the scalar types that their aliases name: `int*` for `iterator` of `V<int>`, which is
// `typename AT<int>::pointer`. The tests of an expression do not all follow such a name, and one that
// does not said no: `requires { a = b; }`.
struct NamedArguments {
    SubstitutionMap mapping;
    std::vector<NodePtr> types;

    NamedArguments(const SubstitutionMap& given, SymbolTable& st, const Scope* scope) {
        for (const auto& [name, arg] : given) {
            NodePtr type = arg ? named(*arg, st, scope) : nullptr;
            if (!type) continue;
            if (types.empty()) mapping = given;
            mapping[name] = type.get();
            types.push_back(std::move(type));
        }
    }
    bool changed() const { return !types.empty(); }

private:
    static NodePtr named(const Node& arg, SymbolTable& st, const Scope* scope) {
        const Node* const name = innermost_name(arg);
        const Node* const type = name ? peel_type_alias_chain(name, st, scope, st.instance_registry()) : nullptr;
        if (!type || type == name || (type->kind != NodeKind::PointerType && type->kind != NodeKind::BuiltinType)
            || tree_has_dependent_name_ref(*type)) return nullptr;
        return with_innermost_name(arg, *type);
    }
};
}  // namespace

bool name_types_of_expression_arguments(SubstitutionMap& mapping, SubstitutionPackMap& packs, std::vector<NodePtr>& storage,
                                        SymbolTable& st, const Scope* scope, bool& waits) {
    return holds_type_of_an_expression(mapping, packs, st, scope)
        && name_types_of_expressions(mapping, packs, storage, st, scope, waits);
}

// Every candidate of a call asks, and the operators of the library have the same candidates each time: an answer is kept
// for the same constraints, the same arguments and the same place. It is stale when an instance is added, and gone with
// the pass (`clear_satisfaction_cache`): within a pass nobody rewrites a constraint. What is undecided or waits for a class
// is kept for the question that is open (`OpenAnswers`); what was cut short is not.
ConstraintResult evaluate_associated_constraints(
        const AssociatedConstraints& c, const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping, SymbolTable& st,
        const Scope* scope) {
    if (!c.first()) return judge_associated_constraints(c, mapping, pack_mapping, st, scope);
    const NamedArguments named(mapping, st, scope);
    if (named.changed()) return evaluate_associated_constraints(c, named.mapping, pack_mapping, st, scope);
    if (holds_type_of_an_expression(mapping, pack_mapping, st, scope)) {
        SubstitutionMap types = mapping;
        SubstitutionPackMap packs = pack_mapping;
        std::vector<NodePtr> storage;
        bool waits = false;
        const bool changed = name_types_of_expressions(types, packs, storage, st, scope, waits);
        if (waits) {
            ConstraintResult r = judge_associated_constraints(c, types, packs, st, scope);
            note_class_request_waited_for();
            r.undecided = true;
            return r;
        }
        if (changed) return evaluate_associated_constraints(c, types, packs, st, scope);
    }
    const auto judge = [&] { return judge_associated_constraints(c, mapping, pack_mapping, st, scope); };
    const auto written = [](const Node* n) { return n ? address(n) + ':' + std::to_string(n->serial) : std::string(); };
    const std::string key = satisfaction_key(written(c.head) + '&' + written(c.trailing) + ':'
                                                 + address(current_substitution_scope()), mapping, pack_mapping, scope);
    if (key.empty()) return judge();
    const auto instances = [&] { return st.instance_registry() ? st.instance_registry()->entries().size() : 0; };
    const std::size_t before = instances();
    const long cuts = g_cut_evaluations, waits = class_requests_waited_for(), guesses = undecided_alias_pick_count(),
        nameless = nameless_requests();
    const auto final_answer = [&](const ConstraintResult& r) {
        return !r.undecided && cuts == g_cut_evaluations && waits == class_requests_waited_for()
            && guesses == undecided_alias_pick_count() && nameless == nameless_requests() && before == instances();
    };
    auto& kept = satisfaction_cache(st).associated;
    if (const auto hit = kept.find(key); hit != kept.end() && hit->second.instances == before) {
        const ConstraintResult answer = hit->second.result;
        static bool checking = false;   // the second judgement takes the kept answers inside it as they are
        if (semantics::fold_maps_checked() && !checking) {
            checking = true;
            const ConstraintResult now = judge();
            checking = false;
            if (final_answer(now) && (now.satisfied != answer.satisfied || now.ill_formed != answer.ill_formed)) {
                std::fprintf(stderr, "cpplet: CPPLET_DBG_FOLD_MAPS: the kept satisfaction %d of the constraint at %u:%u is stale\n",
                             answer.satisfied, c.first()->start_loc.line, c.first()->start_loc.column);
                std::abort();
            }
        }
        return answer;
    }
    const DecltypeAnswersKept one_question;
    if (const auto hit = open_answers(st).associated.find(key); hit != open_answers(st).associated.end()) {
        const OpenAssociated& a = hit->second;
        if (a.waits) note_class_request_waited_for();
        if (a.guesses) note_undecided_alias_pick();
        if (a.nameless) note_nameless_request();
        return a.result;
    }
    const ConstraintResult result = judge();
    // The judgement itself can make the class whose member an argument names, after the tests have read the name.
    if (!result.satisfied && before != instances() && NamedArguments(mapping, st, scope).changed())
        return evaluate_associated_constraints(c, mapping, pack_mapping, st, scope);
    if (final_answer(result)) satisfaction_cache(st).associated[key] = {result, before};
    else if (cuts == g_cut_evaluations && before == instances())
        open_answers(st).associated.emplace(key, OpenAssociated{result, waits != class_requests_waited_for(),
                                                                guesses != undecided_alias_pick_count(),
                                                                nameless != nameless_requests()});
    return result;
}

namespace {
// Does a requires-expression hold a simple (`expr;`) or compound
// (`{ expr } …;`) requirement — the two forms `eval_requires_expr`
// decides through the optimistic `well_formed` walker? Its type
// (`typename X;`) and nested (`requires B;`) requirements are decided
// by membership checks and by `evaluate_constraint` itself.
// Does a type spell (through the alias declarations its names are
// pinned to) a `decltype(expr)` — a type whose validity is that of an
// EXPRESSION (`typename sel_t<T>;` with `sel_t = decltype(f(…))`)?
bool type_reaches_decltype(const Node& n, int alias_hops) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    if (alias_hops < 8 && n.resolved_decl && n.resolved_decl->ast_node
        && (n.resolved_decl->kind == DeclKind::Type
            || n.resolved_decl->kind == DeclKind::TypeAlias)) {
        // A `using` alias (or alias template): its target.
        const Node* a = n.resolved_decl->ast_node;
        if (a->kind == NodeKind::TemplateDecl && !a->children.empty()
            && a->children.back())
            a = a->children.back().get();
        if (a->kind == NodeKind::UsingAliasDecl
            && type_reaches_decltype(*a, alias_hops + 1))
            return true;
    }
    for (const auto& c : n.children)
        if (c && type_reaches_decltype(*c, alias_hops)) return true;
    return false;
}

bool has_expression_requirement(const Node& re) {
    if (re.children.empty() || !re.children.back()) return true;
    const Node& body = *re.children.back();
    if (body.kind != NodeKind::Block) return true;
    for (std::size_t i = 0; i < body.children.size(); ++i) {
        const Node* c = body.children[i].get();
        if (!c) continue;
        if (c->kind == NodeKind::TokenKw
            && (c->keyword_id == KeywordId::Typename
                || c->keyword_id == KeywordId::Requires)) {
            ++i;   // its operand is the next sibling
            // A type requirement on a `decltype` type is an expression
            // requirement in disguise.
            if (c->keyword_id == KeywordId::Typename
                && i < body.children.size() && body.children[i]
                && type_reaches_decltype(*body.children[i], 0))
                return true;
            continue;
        }
        if (c->kind == NodeKind::ExprStmt || c->kind == NodeKind::Block)
            return true;
    }
    return false;
}

bool reaches_requires_expr(const Node& n, const Scope* scope, int depth) {
    if (depth > kSubsumptionDepthLimit) return true;   // concept nesting: give up, unproven
    if (n.kind == NodeKind::RequiresExpr && has_expression_requirement(n))
        return true;
    if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
        && n.children[0]) {
        if (const Declaration* cd = lookup_concept(*n.children[0], scope)) {
            if (const Node* body = cd->associated_constraints().head)
                if (reaches_requires_expr(*body, scope, depth + 1)) return true;
        }
    }
    for (const auto& c : n.children)
        if (c && reaches_requires_expr(*c, scope, depth)) return true;
    return false;
}
}  // namespace

bool constraint_reaches_requires_expr(const Node& expr, const Scope* scope) {
    return reaches_requires_expr(expr, scope, 0);
}

bool associated_constraints_dependent(const AssociatedConstraints& c) {
    return (c.head && tree_has_dependent_name_ref(*c.head))
        || (c.trailing && tree_has_dependent_name_ref(*c.trailing));
}

namespace {
// `C<int>{}.v` is `C<int>::v` where `v` is a static member ([class.static.general]/1):
// `static_member_constant` reads no other.
void name_members_of_objects(Node& n) {
    for (auto& c : n.children) {
        if (!c) continue;
        name_members_of_objects(*c);
        if (c->kind != NodeKind::MemberAccess || c->punct_id == PunctuatorId::Arrow || c->children.size() != 2
            || !c->children[0] || !c->children[1] || c->children[1]->kind != NodeKind::NameRef) continue;
        const Node* const object = ast_helpers::peel_parens(c->children[0].get());
        if (!object || object->kind != NodeKind::CallExpr || !holds_object_of_class_template(*object)
            || !object->children[1]->children.empty()) continue;
        NodePtr name = deep_copy(*c);
        name->kind = NodeKind::QualifiedName;
        name->punct_id = PunctuatorId::Invalid;
        name->children[0] = deep_copy(*object->children[0]);
        c = std::move(name);
    }
}

// Is there a name in `n` that the templates of the unit can give a value? A concept-id and a
// requires-expression have theirs from the evaluator of constraints alone.
bool holds_name_with_a_value(const Node& n, const Scope* scope) {
    if (n.kind == NodeKind::RequiresExpr || (n.kind == NodeKind::TemplateId && is_concept_id_node(n, scope))) return false;
    if (n.kind == NodeKind::TemplateId || n.kind == NodeKind::QualifiedName || n.kind == NodeKind::NameRef) return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && holds_name_with_a_value(*c, scope); });
}

bool holds_constraint(const Node& n, const Scope* scope) {
    return n.kind == NodeKind::RequiresExpr || (n.kind == NodeKind::TemplateId && is_concept_id_node(n, scope))
        || std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && holds_constraint(*c, scope); });
}

// Puts `true` or `false` into `to`, a copy of the operand `from`, for each requires-expression and concept-id in it:
// `requires { V::b; } == false`, `C<T> + C<U> == 1`. False when one of them has no value.
bool put_values_of_constraints(const Node& from, NodePtr& to, const SubstitutionMap& mapping,
                               const SubstitutionPackMap& packs, SymbolTable& st, const Scope* scope) {
    if (from.kind == NodeKind::LambdaExpr) return true;
    if (from.kind == NodeKind::RequiresExpr || (from.kind == NodeKind::TemplateId && is_concept_id_node(from, scope))) {
        const ConstraintResult r = evaluate_constraint(from, mapping, packs, st, scope);
        if (r.undecided) return false;
        to = std::make_unique<Node>();
        to->kind = NodeKind::BoolLit;
        to->keyword_id = r.satisfied ? KeywordId::True : KeywordId::False;
        to->start_loc = from.start_loc;
        to->end_loc = from.end_loc;
        return true;
    }
    for (std::size_t i = 0; i < from.children.size(); ++i)
        if (from.children[i] && !put_values_of_constraints(*from.children[i], to->children[i], mapping, packs, st, scope))
            return false;
    return true;
}

// The value of `expr`, which names no template parameter, with every template of the
// translation unit at hand: `C<int>::v` of a base of the class, `C<int>{}` converted to an
// arithmetic type, `C<int>{}.v`.
// `trait_waits`: it has none, and rests on a trait of the compiler that has no answer yet, or on a class that is not made
// yet and is asked for, `big<T>` with `sizeof(Box<T>) > 4`.
NodePtr constant_with_all_templates(const Node& expr, SymbolTable& st, const Scope* scope, bool* trait_waits = nullptr) {
    if (!st.tu_root() || tree_has_dependent_name_ref(expr)) return nullptr;
    // `!N` with 0 for `N` names nothing any more.
    if (!holds_name_with_a_value(expr, scope))
        return holds_constraint(expr, scope) ? nullptr : semantics::try_fold_constant(expr, st, scope, /*enumerators=*/true);
    Node wrapper;
    wrapper.kind = NodeKind::ExprStmt;
    wrapper.children.push_back(deep_copy(expr));
    name_members_of_objects(wrapper);
    std::string before;
    for (;;) {
        semantics::fold_variable_templates_in(wrapper, {st.tu_root()}, &st);
        inline_static_member_constants(wrapper, st, scope, 0);
        if (NodePtr value = semantics::try_fold_constant(*wrapper.children[0], st, scope, /*enumerators=*/true)) return value;
        // `v = is_same_v<T, U>` is a trait of the compiler once the names are gone,
        // and its answer may name the next template (`conditional_t<…>::value`).
        if (!semantics::holds_type_trait(wrapper)) {
            if (trait_waits && !semantics::in_final_fold() && semantics::request_classes_of_objects(wrapper, st)) *trait_waits = true;
            return nullptr;
        }
        std::string shape;
        append_node_shape(wrapper, shape);
        if (shape == before) break;
        before = std::move(shape);
        semantics::fold_intrinsics(wrapper, st);
    }
    if (trait_waits) *trait_waits = true;
    return nullptr;
}
}  // namespace

// Contract in constraint.h.
std::optional<bool> condition_with_all_templates(const Node& expr, SymbolTable& st, const Scope* scope, bool* trait_waits) {
    Node cast;
    cast.kind = NodeKind::CastExpr;
    cast.start_loc = expr.start_loc;
    cast.end_loc = expr.end_loc;
    cast.children.push_back(std::make_unique<Node>());
    cast.children[0]->kind = NodeKind::BuiltinType;
    cast.children[0]->keyword_id = KeywordId::Bool;
    cast.children.push_back(deep_copy(expr));
    const NodePtr value = constant_with_all_templates(cast, st, scope, trait_waits);
    if (!value || value->kind != NodeKind::BoolLit) return std::nullopt;
    return value->keyword_id == KeywordId::True;
}

namespace {
bool holds_noexcept_operator(const Node& n) {
    if (n.kind == NodeKind::NoexceptExpr) return true;
    // A requires-expression's operands are its own question.
    if (n.kind == NodeKind::RequiresExpr) return false;
    for (const auto& c : n.children) {
        if (c && holds_noexcept_operator(*c)) return true;
    }
    return false;
}
}  // namespace

// The scope of the requires-expression around `scope` that declares a name of `n` as its parameter.
static const Scope* requirement_scope_named(const Node& n, const Scope* scope) {
    if (n.kind == NodeKind::NameRef && !n.text.empty()) {
        for (const Scope* s = scope; s && s->ast_node && s->ast_node->kind == NodeKind::RequiresExpr; s = s->parent) {
            const auto* const found = s->find_direct(n.text);
            if (found && found->size() == 1 && found->front()->synthesized_type) return s;
        }
    }
    for (const auto& c : n.children) {
        if (!c) continue;
        if (const Scope* s = requirement_scope_named(*c, scope)) return s;
    }
    return nullptr;
}

static void clear_dependence(Node& n) {
    n.is_dependent = false;
    for (const auto& c : n.children)
        if (c) clear_dependence(*c);
}

// Replaces each `decltype(e)` in `n` whose `e` names a parameter of the template, or of the
// requires-expression around the atom, by the type it denotes under the arguments: `substitute`
// loses what such a name stands for. `NoType`: one of them denotes none. `Waits`: the type of one is not known yet, and
// its name `t` would be the `t` of the next requires-expression that it is an argument for, `K<decltype(f(t))>`.
enum class ParameterTypes { Named, NoType, Waits };
static ParameterTypes name_parameter_types(NodePtr& n, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                           SymbolTable& st, const Scope* scope, bool& changed) {
    if (n->kind == NodeKind::RequiresExpr) return ParameterTypes::Named;   // reads its operands in its own scope
    if (n->kind != NodeKind::DecltypeExpr) {
        ParameterTypes all = ParameterTypes::Named;
        for (auto& c : n->children) {
            if (!c) continue;
            const ParameterTypes one = name_parameter_types(c, mapping, packs, st, scope, changed);
            if (one == ParameterTypes::NoType) return one;
            if (one == ParameterTypes::Waits) all = one;
        }
        return all;
    }
    NodePtr type = param_decltype_through_mapping(*n, mapping, packs, st);
    if (!type) {
        const Scope* const params = parameter_scope_of_atom(*n, mapping, packs, st, scope);
        const Scope* const required = requirement_scope_named(*n, scope);
        const bool of_parameters = params != scope || required;
        if (!of_parameters && !makes_undeduced_class(*n, scope)) return ParameterTypes::Named;
        SubstitutionResult sub = substitute(*n, mapping, packs, st.target_info());
        if (!sub.ok || !sub.tree) return ParameterTypes::Named;
        if (params != scope) pin_parameters(*sub.tree, *params);
        for (const Scope* s = required; s && s->ast_node && s->ast_node->kind == NodeKind::RequiresExpr; s = s->parent)
            pin_parameters(*sub.tree, *s);
        if (tree_has_dependent_name_ref(*sub.tree)) return ParameterTypes::Named;
        clear_dependence(*sub.tree);
        // `isbox<decltype(Box(u))>`
        if (!semantics::deduce_classes_in(st, *sub.tree, required ? required : params) && !of_parameters) return ParameterTypes::Named;
        if (type_provably_ill_formed(*sub.tree, st, params)) return ParameterTypes::NoType;
        type = reduce_decltype_template_arg(*sub.tree, st, params);
        if (!type) return required ? ParameterTypes::Waits : ParameterTypes::Named;
    }
    type->start_loc = n->start_loc;
    type->end_loc = n->end_loc;
    n = std::move(type);
    changed = true;
    return ParameterTypes::Named;
}

// Is a concept-id, a requires-expression or a constant made from one part of `n`?
static bool asks_a_concept(const Node& n, int depth) {
    if (n.kind == NodeKind::RequiresExpr || requirement_behind_constant(n, depth)) return true;
    if (n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        const Node& head = *n.children[0];
        const Declaration* d = head.resolved_decl;
        if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
            d = head.children.back()->resolved_decl;
        if (d && d->kind == DeclKind::Concept) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && asks_a_concept(*c, depth); });
}

const Node* requirement_behind_constant(const Node& name, int depth) {
    const Declaration* const d = name.kind == NodeKind::NameRef && depth < 16 ? name.resolved_decl : nullptr;
    const Node* const var = d && d->kind == DeclKind::Variable && d->is_constexpr ? d->ast_node.get() : nullptr;
    if (!var || var->kind != NodeKind::VarDecl || var->children.size() < 3 || !var->children[0] || !var->children[2]) return nullptr;
    const Node* const type = ast_helpers::peel_cv(var->children[0].get());
    return type && type->kind == NodeKind::BuiltinType && type->keyword_id == KeywordId::Bool
        && asks_a_concept(*var->children[2], depth + 1) && !tree_has_dependent_name_ref(*var->children[2])
        ? var->children[2].get() : nullptr;
}

static ConstraintResult evaluate_here(const Node& expr, const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st, const Scope* scope);

static thread_local std::optional<SourceLocation> atom_asking_itself;
std::optional<SourceLocation> take_atom_asking_itself() { return std::exchange(atom_asking_itself, std::nullopt); }

// `[](T x) { return x; }` in a concept or a requires-clause: one class stands here for the closures of every `T`.
static bool holds_closure_of_every_argument(const Node& n, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                            bool in_closure = false) {
    if (in_closure && n.kind == NodeKind::NameRef && (mapping.count(n.text) || packs.count(n.text))) return true;
    in_closure = in_closure || n.kind == NodeKind::LambdaExpr;
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && holds_closure_of_every_argument(*c, mapping, packs, in_closure); });
}

// See constraint.h.
bool refused_as_a_requirement(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                              SymbolTable& st, const Scope* scope) {
    std::string key = "atom|" + address(current_substitution_scope()) + '|' + address(&atom) + ':' + std::to_string(atom.serial) + '|';
    append_exact(atom, key);
    std::unique_ptr<Node>& question = satisfaction_cache(st).questions[std::move(key)];
    if (!question) {
        const auto around = [](NodeKind kind, NodePtr part) {
            auto n = std::make_unique<Node>();
            n->kind = kind;
            n->start_loc = part->start_loc;
            n->end_loc = part->end_loc;
            n->children.push_back(std::move(part));
            return n;
        };
        question = around(NodeKind::RequiresExpr, around(NodeKind::Block, around(NodeKind::ExprStmt, deep_copy(atom))));
        question->requires_definition_scope = current_substitution_scope();
    }
    const ConstraintResult r = eval_requires_expr(*question, mapping, packs, st,
                                                  parameter_scope_of_atom(atom, mapping, packs, st, scope));
    return !r.satisfied && !r.undecided;
}

// An atom that neither the evaluation here nor another atom in it has a value for is one for the backend.
ConstraintResult evaluate_constraint(const Node& expr,
                                      const SubstitutionMap& mapping,
                                      const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st,
                                      const Scope* scope) {
    static thread_local long left_to_the_backend = 0;
    const bool whole = expr.kind != NodeKind::ParenExpr && expr.kind != NodeKind::FoldExpr
        && !(expr.kind == NodeKind::BinaryOp
             && (expr.punct_id == PunctuatorId::LogicalAnd || expr.punct_id == PunctuatorId::LogicalOr));
    const bool of_closures = whole && holds_closure_of_every_argument(expr, mapping, pack_mapping);
    const bool atom = of_closures
        || (whole && expr.kind != NodeKind::RequiresExpr && expr.kind != NodeKind::IntegerLit && expr.kind != NodeKind::BoolLit
            && expr.kind != NodeKind::TokenKw   // of `explicit constexpr S(int);`, no condition
            && !(expr.kind == NodeKind::TemplateId && is_concept_id_node(expr, scope)));
    if (atom)
        if (const std::optional<bool> value = semantics::known_value_of_atom(expr, mapping, pack_mapping, st, scope, of_closures))
            return {*value, *value ? nullptr : &expr};
    // The function that the backend runs has closures of its own.
    if (of_closures && semantics::note_atom(expr, mapping, pack_mapping, st, scope, /*of_closures=*/true)) {
        ++left_to_the_backend;
        return {true, nullptr, true};
    }
    // One that asks itself, `requires (__is_constructible(T, U))` of a constructor that takes part in the answer, has no
    // value ([temp.constr.atomic]/3, an error for every compiler where the constructor is chosen).
    struct Asked {
        const Node& atom;
        const SubstitutionMap& mapping;
        const SubstitutionPackMap& packs;
        const Scope* scope;
        const Asked* outer;
        int within_atoms, within_requires;
    };
    static thread_local const Asked* asked = nullptr;
    const bool in_requires = asked && asked->atom.kind == NodeKind::RequiresExpr;
    const Asked question{expr, mapping, pack_mapping, scope, asked, asked ? asked->within_atoms + !in_requires : 0,
                         asked ? asked->within_requires + in_requires : 0};
    const bool asks = atom || expr.kind == NodeKind::RequiresExpr;
    if (asks)
        for (const Asked* a = asked; a; a = a->outer)
            if (a->atom.kind == expr.kind && a->atom.start_loc.line == expr.start_loc.line
                && a->atom.start_loc.column == expr.start_loc.column
                && semantics::is_one_question({a->atom, a->mapping, a->packs, a->scope}, {expr, mapping, pack_mapping, scope})) {
                // `s << t` in the clause of an `operator<<` that takes these operands. No answer comes from anywhere else.
                if (!atom) throw EndlessConstraint{expr.start_loc, expr.tu_index};
                note_cut_evaluation();
                while (a->outer) a = a->outer;
                atom_asking_itself = a->atom.start_loc;
                return {true, nullptr, true};
            }
    // One that is asked within another and has no value has none until the outermost is answered. To find that out each
    // time takes 2^n steps where each of n functions has two constraints that call the next. The value: did an atom in it
    // wait for the backend?
    static thread_local std::unordered_map<std::string, bool> undecided_within;
    const std::size_t instances = st.instance_registry() ? st.instance_registry()->entries().size() : 0;
    const auto key = [&] { return semantics::key_of_question({expr, mapping, pack_mapping, scope}) + '|' + std::to_string(instances); };
    if (atom && question.within_atoms && !undecided_within.empty()) {
        if (const auto known = undecided_within.find(key()); known != undecided_within.end()) {
            if (known->second) ++left_to_the_backend;
            return {true, nullptr, true};
        }
    }
    const long left = left_to_the_backend, cuts = g_cut_evaluations;
    const ConstraintResult r = [&] {
        if (!asks) return evaluate_here(expr, mapping, pack_mapping, st, scope);
        refuse_too_deep(atom ? question.within_atoms : question.within_requires, expr);
        const Restored<const Asked*> outer(asked);
        asked = &question;
        return evaluate_here(expr, mapping, pack_mapping, st, scope);
    }();
    if (!question.within_atoms) undecided_within.clear();
    if (atom && r.undecided && left == left_to_the_backend) {
        if (semantics::note_atom(expr, mapping, pack_mapping, st, scope)) ++left_to_the_backend;
        // What is no valid expression with these arguments is not satisfied ([temp.constr.atomic]/3).
        else if (semantics::is_atom_without_value(expr, mapping, pack_mapping, scope)
                 && refused_as_a_requirement(expr, mapping, pack_mapping, st, scope)) return {false, &expr, false, true};
    }
    if (atom && question.within_atoms && r.undecided && cuts == g_cut_evaluations) undecided_within.emplace(key(), left != left_to_the_backend);
    return r;
}

static ConstraintResult evaluate_here(const Node& expr, const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping,
                                      SymbolTable& st, const Scope* scope) {
    const semantics::AsksTheBackend asks;
    // `same<decltype(a), int>`, `Is<decltype(a)>::value`, `__is_same(decltype(a), int)`.
    if ((expr.kind == NodeKind::TemplateId || expr.kind == NodeKind::QualifiedName
         || expr.kind == NodeKind::CallExpr || expr.kind == NodeKind::BinaryOp || expr.kind == NodeKind::UnaryOp)
        && !(expr.kind == NodeKind::BinaryOp && (expr.punct_id == PunctuatorId::LogicalAnd
                                                 || expr.punct_id == PunctuatorId::LogicalOr))
        && has_decltype(expr)) {
        NodePtr named = deep_copy(expr);
        bool changed = false;
        const ParameterTypes types = name_parameter_types(named, mapping, pack_mapping, st, scope, changed);
        if (types == ParameterTypes::NoType) return {false, &expr, false, true};
        if (types == ParameterTypes::Waits) return {true, nullptr, true};
        if (changed) {
            ConstraintResult r = evaluate_constraint(*named, mapping, pack_mapping, st, scope);
            if (r.failed_at) r.failed_at = &expr;
            return r;
        }
    }
    if (expr.kind == NodeKind::FoldExpr) {
        // Expand through the same pack substitution as an ordinary fold,
        // then evaluate its concept atoms and logical operators normally.
        SubstitutionResult sub = substitute(expr, mapping, pack_mapping, st.target_info());
        if (sub.ok && sub.tree && sub.tree->kind != NodeKind::FoldExpr) {
            auto result = evaluate_constraint(*sub.tree, {}, {}, st, scope);
            if (result.failed_at) result.failed_at = &expr;
            return result;
        }
        return {true, nullptr, true};
    }
    if (expr.kind == NodeKind::BoolLit) {
        const bool v = (expr.keyword_id == KeywordId::True);
        return {v, v ? nullptr : &expr};
    }
    if (expr.kind == NodeKind::ParenExpr && expr.children.size() == 1) {
        return evaluate_constraint(*expr.children[0], mapping, pack_mapping,
                                     st, scope);
    }
    if (const Node* const value = requirement_behind_constant(expr)) {
        ConstraintResult r = evaluate_constraint(*value, {}, {}, st, expr.resolved_decl->owning_scope);
        if (r.failed_at) r.failed_at = &expr;
        return r;
    }
    // `&&` / `||`: `kleene_logical` above.
    if (expr.kind == NodeKind::BinaryOp && expr.children.size() == 2) {
        const bool is_and = expr.punct_id == PunctuatorId::LogicalAnd;
        const bool is_or = expr.punct_id == PunctuatorId::LogicalOr;
        if (is_and || is_or) {
            return kleene_logical(*expr.children[0], *expr.children[1],
                                  is_and, mapping, pack_mapping, st, scope);
        }
    }
    if ((expr.kind == NodeKind::BinaryOp || expr.kind == NodeKind::CallExpr || expr.kind == NodeKind::CastExpr
         || expr.kind == NodeKind::NamedCast) && holds_constraint(expr, scope)) {
        NodePtr valued = deep_copy(expr);
        if (!put_values_of_constraints(expr, valued, mapping, pack_mapping, st, scope)) return {true, nullptr, true};
        ConstraintResult r = evaluate_constraint(*valued, mapping, pack_mapping, st, scope);
        if (r.failed_at) r.failed_at = &expr;
        return r;
    }
    // A type that cannot be formed makes the atom invalid
    // ([temp.constr.atomic]/3): `is_invocable_v<F, iter_t<int>>`,
    // also behind a `!`.
    if (expr.kind != NodeKind::RequiresExpr
        && !(expr.kind == NodeKind::TemplateId && is_concept_id_node(expr, scope))
        && names_missing_argument(expr, mapping, pack_mapping, st, scope))
        return {false, &expr, false};
    if (expr.kind != NodeKind::RequiresExpr
        && !(expr.kind == NodeKind::TemplateId && is_concept_id_node(expr, scope))
        && expression_names_ill_formed_type(expr, mapping, pack_mapping, st, scope))
        return {false, &expr, false, true};
    // `T::value == 1` with a private `value` is none for the one who names the concept.
    if (expr.kind != NodeKind::RequiresExpr && !(expr.kind == NodeKind::TemplateId && is_concept_id_node(expr, scope))
        && names_member_of_parameter(expr, mapping)) {
        const SubstitutionResult sub = substitute(expr, mapping, pack_mapping, st.target_info());
        if (sub.ok && sub.tree && names_inaccessible_member(*sub.tree, st, scope, concept_use_scope(scope, nullptr)))
            return {false, &expr, false, true};
    }
    // `R::size() <= 1` with a `size` that needs an object is no expression.
    if (expr.kind == NodeKind::BinaryOp || expr.kind == NodeKind::CallExpr || expr.kind == NodeKind::UnaryOp
        || expr.kind == NodeKind::CastExpr || expr.kind == NodeKind::NamedCast) {
        if (calls_qualified_name(expr)) {
            const SubstitutionResult sub = substitute(expr, mapping, pack_mapping, st.target_info());
            if (sub.ok && sub.tree && !tree_has_dependent_name_ref(*sub.tree)
                && names_misused_member(*sub.tree, MemberUse::Value, st, parameter_scope_of_atom(expr, mapping, pack_mapping, st, scope),
                                        concept_use_scope(scope, nullptr)))
                return {false, &expr, false, true};
        }
    }
    if (expr.kind == NodeKind::UnaryOp
        && expr.punct_id == PunctuatorId::LogicalNot
        && expr.children.size() == 1) {
        // `!E` is one atom: without a value of `E` it is not satisfied
        // ([temp.constr.atomic]/3).
        if (names_member_of_scalar(expr, mapping)) return {false, &expr, false, true};
        SubstitutionResult sub = substitute(expr, mapping, pack_mapping, st.target_info());
        const bool known = sub.ok && sub.tree && !tree_has_dependent_name_ref(*sub.tree);
        if (known && names_missing_member(*sub.tree, st, scope)) return {false, &expr, false, true};
        // Nor is it where a `sizeof` in it has no value.
        if (known) {
            const NodePtr sizes = deep_copy(*sub.tree);
            if (!fold_sizeof_in_place(*sizes, st, parameter_scope_of_atom(expr, mapping, pack_mapping, st, scope),
                                      mapping, pack_mapping)) return {false, &expr, false, true};
        }
        auto r = evaluate_constraint(*expr.children[0], mapping,
                                       pack_mapping, st, scope);
        // `!V::k` with an `int k`: the operand is no constraint, `!` makes it a `bool`. For an
        // object of a class it may be an operator function.
        if (r.undecided && known) {
            const NodePtr value = constant_with_all_templates(*sub.tree, st, scope);
            if (value && value->kind == NodeKind::BoolLit) {
                const bool v = value->keyword_id == KeywordId::True;
                return {v, v ? nullptr : &expr};
            }
        }
        return {!r.satisfied, r.failed_at, r.undecided};
    }
    // `c ? a : b` is the value of the arm `c` selects ([expr.cond]/1), so
    // a trait whose base reads `bool_constant<N ? X<T>::value : Y<T>::value>`
    // answers instead of staying undecided.
    if (expr.kind == NodeKind::TernaryExpr && expr.children.size() == 3
        && expr.children[0] && expr.children[1] && expr.children[2]) {
        auto c = evaluate_constraint(*expr.children[0], mapping, pack_mapping, st, scope);
        if (c.undecided) {
            const SubstitutionResult sub = substitute(*expr.children[0], mapping, pack_mapping, st.target_info());
            const auto v = sub.ok && sub.tree ? condition_with_all_templates(*sub.tree, st, scope) : std::nullopt;
            if (!v) return {true, nullptr, true};
            c.satisfied = *v;
        }
        return evaluate_constraint(*expr.children[c.satisfied ? 1 : 2], mapping,
                                   pack_mapping, st, scope);
    }
    // #2943 — an atom holding a `noexcept(e)` its template's pattern left
    // unfolded (`concept NT = noexcept(T());`, `requires (noexcept(T()))`):
    // [temp.constr.atomic]/3 checks it after substitution, so it is the
    // specialisation's operand that is asked.
    if (holds_noexcept_operator(expr)) {
        SubstitutionResult sub = substitute(expr, mapping, pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree || tree_has_dependent_name_ref(*sub.tree)) {
            return {true, nullptr, true};
        }
        const auto v = semantics::evaluate_instance_exception_condition(*sub.tree, st, scope, /*settle=*/true,
                                                                        /*waits=*/true);
        if (!v) return {true, nullptr, true};
        return {*v, *v ? nullptr : &expr};
    }
    if (expr.kind == NodeKind::TemplateId) {
        // First try the concept path. Concepts produce a real
        // verdict; var-templates / unknown names fall through to
        // the var-template fold below.
        if (is_concept_id_node(expr, scope)) {
            return eval_concept_id(expr, mapping, pack_mapping, st, scope);
        }
        // CB-105 — variable-template TemplateId
        // (`is_integral_v<InputIt>`, etc.). The fold_variable_templates
        // pass inlines var-templates eagerly during the
        // pre-instantiation rewrite, but a constraint expression on
        // a template member's `requires` clause references the
        // template parameter directly (`InputIt` is dependent at
        // fold time), so the TemplateId survives intact into
        // constraint evaluation. Substitute the dependent args here
        // and run a one-shot var-template fold on the result; the
        // inlined initializer is typically a trait CallExpr
        // (`__is_integral(int*)`) which the CallExpr branch below
        // folds to a BoolLit. Without this the picker rejected the
        // overload whose constraint was `!is_integral_v<T>` for a
        // pointer T, leaving only the wrong-arg non-template
        // candidate viable.
        ConstraintResult folded;
        if (fold_atom_verdict(expr, expr, mapping, pack_mapping, st, scope,
                               /*chain_qname=*/true, folded)) {
            return folded;
        }
        // `T::template v<int>` where the class has no `v`: not satisfied
        // ([temp.constr.atomic]/3).
        if (names_member_of_scalar(expr, mapping)) return {false, &expr, false, true};
        if (expr.children[0] && expr.children[0]->kind == NodeKind::QualifiedName) {
            const SubstitutionResult sub =
                substitute(*expr.children[0], mapping, pack_mapping, st.target_info());
            if (sub.ok && sub.tree && names_missing_member(*sub.tree, st, scope))
                return {false, &expr, false, true};
        }
        return eval_concept_id(expr, mapping, pack_mapping, st, scope);
    }
    // `Trait<args>::value` atom (#719). `fold_variable_templates`
    // inlines a VARIADIC var-template concept body only one step —
    // `is_constructible_v<T, Args...>` becomes
    // `is_constructible<T, Args...>::value` — and then stops, because
    // an unexpanded dependent pack defers the value-alias fold
    // (#223 / CB-236). The non-variadic spelling folds all the way
    // down to the trait CallExpr, so this half-folded QualifiedName
    // is what the variadic std concepts (`constructible_from` and
    // everything layered on it) actually present here, and no branch
    // claimed it — they all took the fail-open "satisfied" default.
    // The pack is bound by the time we get here, so the same fold the
    // TemplateId branch runs can finish the job.
    if (expr.kind == NodeKind::QualifiedName && expr.children.size() >= 2) {
        const Node* head = expr.children[expr.children.size() - 2].get();
        if (head && head->kind == NodeKind::TemplateId) {
            ConstraintResult folded;
            if (fold_atom_verdict(expr, *head, mapping, pack_mapping, st,
                                   scope, /*chain_qname=*/false, folded)) {
                return folded;
            }
        }
    }
    if (expr.kind == NodeKind::RequiresExpr) {
        // Every candidate of a call asks the same requirement again. Its access checks may depend on
        // the place that asks.
        return kept_satisfaction(
            satisfaction_key(address(&expr) + ':' + std::to_string(expr.serial) + ':' + address(scope) + ':'
                                 + address(current_substitution_scope()), mapping, pack_mapping, scope),
            expr, mapping, pack_mapping, st, scope, [&] {
                return eval_requires_expr(expr, mapping, pack_mapping, st,
                                          parameter_scope_of_atom(expr, mapping, pack_mapping, st, scope));
            });
    }
    // Trait-style CallExpr (`__is_integral(T)` and friends) used as a
    // concept's whole body. Substitute against the mapping so a
    // dependent argument resolves to a concrete type, then ask the
    // shared intrinsic folder for a verdict. If it folds to a
    // BoolLit, that's the answer; otherwise leave the default in
    // place so unsupported shapes don't accidentally claim "false".
    if (expr.kind == NodeKind::CallExpr) {
        SubstitutionResult sub = substitute(expr, mapping, pack_mapping, st.target_info());
        if (sub.ok && sub.tree && sub.tree->kind == NodeKind::CallExpr) {
            // A `reduce_member_alias_args_all(*sub.tree, st)` used to
            // run here (#494 concepts cluster); RETIRED in C-5 with the
            // other three — see the evidence at the wrapper site above.
            NodePtr folded = fold_trait(*sub.tree, st, scope);
            if (folded && folded->kind == NodeKind::BoolLit) {
                const bool v = (folded->keyword_id == KeywordId::True);
                return {v, v ? nullptr : &expr};
            }
            // #2946 — a call of a constexpr function.
            ConstraintResult called;
            if (constexpr_call_atom_verdict(*sub.tree, expr, st, called)) {
                return called;
            }
            // #3339 — `p.big(1)`, `is_even(4)`: a call the constant folder
            // computes, when its value is a `bool`.
            NodePtr value = semantics::try_fold_constant(*sub.tree, st, scope, /*enumerators=*/true);
            if (value && value->kind == NodeKind::BoolLit) {
                const bool v = (value->keyword_id == KeywordId::True);
                return {v, v ? nullptr : &expr};
            }
            if (!tree_has_dependent_name_ref(*sub.tree))
                (void)request_qualifying_classes(*sub.tree, st);
        }
    }
    // Atoms that are ordinary integral constant expressions —
    // `sizeof(T) == 8`, `N > 0`, `sizeof(T) * 8 >= 64`. None of the
    // branches above claim them (they're neither a concept-id nor a
    // trait CallExpr), so without a verdict here they reached the
    // default-satisfied fallthrough below and EVERY specialization
    // passed the constraint. Substitute, turn the `sizeof`s over
    // builtin type shapes into literals, and hand the result to the
    // shared constant folder; anything it can't fold still falls
    // through to the fail-open default.
    // #1152 — a bare non-type parameter (`template<bool B> requires B`)
    // is the same kind of atom once substituted.
    // So is a cast, `static_cast<bool>(sizeof(T) == 4)`, `bool(…)`, `(bool)…`.
    if (expr.kind == NodeKind::BinaryOp || expr.kind == NodeKind::UnaryOp
        || expr.kind == NodeKind::NameRef || expr.kind == NodeKind::MemberAccess
        || expr.kind == NodeKind::QualifiedName || expr.kind == NodeKind::CastExpr
        || (expr.kind == NodeKind::NamedCast && expr.keyword_id == KeywordId::StaticCast)
        || (expr.kind == NodeKind::CallExpr && !expr.children.empty() && expr.children[0]
            && expr.children[0]->kind == NodeKind::BuiltinType)) {
        if (names_member_of_scalar(expr, mapping)) return {false, &expr, false, true};
        // `sizeof(x)` over a function parameter: see
        // `replace_pinned_variable_sizeof`.
        NodePtr typed;
        if (has_pinned_variable_sizeof(expr)) {
            typed = deep_copy(expr);
            replace_pinned_variable_sizeof(*typed, st);
        }
        SubstitutionResult sub = substitute(typed ? *typed : expr, mapping,
                                            pack_mapping, st.target_info());
        if (sub.ok && sub.tree) {
            if (!fold_sizeof_in_place(*sub.tree, st,
                                      parameter_scope_of_atom(expr, mapping, pack_mapping, st, scope),
                                      mapping, pack_mapping))
                return {false, &expr, false, true};
            // `T::template v<int> == 2`, `v<T> == 2` where `v` is specialised.
            std::vector<const Node*> used;
            variable_templates_used(*sub.tree, st, scope, used);
            if (!used.empty()) semantics::fold_variable_templates_in(*sub.tree, used, &st);
            if (!used.empty() && holds_constraint(*sub.tree, scope)) {   // of `constexpr bool none = !requires { V::b; };`
                const NodePtr named = deep_copy(*sub.tree);
                (void)put_values_of_constraints(*named, sub.tree, {}, {}, st, scope);
            }
            fold_intrinsic_operands_in_place(*sub.tree, st, scope);
            // #3139 — the atom's VALUE: a constexpr call with arguments
            // folds (`D / gcd(N, D)` behind a `ratio`'s `den`).
            NodePtr folded = semantics::try_fold_constant(*sub.tree, st, scope);
            // `requires V::b`: the whole atom is the member.
            for (int hop = 0; !folded && sub.tree->kind == NodeKind::QualifiedName && hop < 16;
                 ++hop) {
                NodePtr v = static_member_constant(*sub.tree, st, scope);
                if (!v) break;
                sub.tree = std::move(v);
                folded = semantics::try_fold_constant(*sub.tree, st, scope);
            }
            if (!folded
                && inline_static_member_constants(*sub.tree, st, scope, 0)) {
                folded = semantics::try_fold_constant(*sub.tree, st, scope);
            }
            if (!folded) {
                std::vector<const Node*> members;
                collect_waiting_member_templates(*sub.tree, st, members);
                folded = constant_with_all_templates(*sub.tree, st, scope);
                if (!folded && !members.empty()) {
                    Node wrapper;
                    wrapper.kind = NodeKind::ExprStmt;
                    wrapper.children.push_back(std::move(sub.tree));
                    semantics::fold_variable_templates_in(wrapper, members, &st);
                    sub.tree = std::move(wrapper.children[0]);
                    folded = semantics::try_fold_constant(*sub.tree,
                                                          st.target_info());
                }
            }
            if (!folded && (sub.tree->kind == NodeKind::BoolLit
                            || sub.tree->kind == NodeKind::IntegerLit)) {
                folded = deep_copy(*sub.tree);
            }
            if (folded) {
                bool v = false;
                bool decided = false;
                if (folded->kind == NodeKind::BoolLit) {
                    v = (folded->keyword_id == KeywordId::True);
                    decided = true;
                } else if (folded->kind == NodeKind::IntegerLit
                           && expr.kind != NodeKind::NameRef
                           && expr.kind != NodeKind::QualifiedName
                           && expr.kind != NodeKind::MemberAccess) {
                    v = (folded->int_value != 0);
                    decided = true;
                }
                // A bare NameRef decides only as a BOOL (`requires B`,
                // `bool B`): the same evaluator also reads a template
                // ARGUMENT as an enable_if-style selector
                // (`qualified_member_provably_missing` leg 1), where an
                // integer index (`tuple_element<I, …>` with I = 0) is
                // no `false` at all.
                if (decided) return {v, v ? nullptr : &expr};
            }
            // `P::den` where the class has no such member: the atom is not
            // satisfied ([temp.constr.atomic]/3).
            if (names_missing_member(*sub.tree, st, scope)) return {false, &expr, false, true};
            if (!tree_has_dependent_name_ref(*sub.tree))
                (void)request_qualifying_classes(*sub.tree, st);
        }
    }
    // Unrecognised shape, or an atom no folder could compute — the
    // historical fail-open `satisfied`, now marked UNDECIDED (#1152):
    // the value is unknown, not true. Each consumer decides what that
    // means for it (constraint.h).
    return {true, nullptr, true};
}

// #3005 — see constraint.h.
bool member_more_constrained(const Node& a, const Node& b, SymbolTable& st,
                             const Scope* scope) {
    auto trailing_of = [](const Node& m) {
        AssociatedConstraints c;
        for (const auto& part : m.children) {
            if (part && part->kind == NodeKind::RequiresClause
                && !part->children.empty() && part->children[0]) {
                c.trailing = part->children[0].get();
            }
        }
        return c;
    };
    const AssociatedConstraints ca = trailing_of(a);
    const AssociatedConstraints cb = trailing_of(b);
    if (!ca) return false;   // unconstrained is never more constrained
    return is_more_constrained(ca, {}, {}, cb, {}, {}, st, scope);
}
