#pragma once

#include "parser/node_link.h"
#include "target/target.h"

#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

struct Node;
using NodePtr = std::unique_ptr<Node>;

// Mapping from template-parameter name → AST subtree to splice in at
// every dependent use of that name. The pointer values are borrowed —
// `substitute` deep-copies each one at every use site, so the caller
// keeps ownership of the originals (typically `TemplateArgList`
// children).
//
// Keyed by `string_view` because the AST's `NameRef::text` is itself a
// view into the source buffer that outlives the symbol table and any
// substitute caller. Don't switch to `std::string` "for safety" — it
// would allocate per-lookup with no upside.
using SubstitutionMap = std::unordered_map<std::string_view, const Node*>;

// Injected-class-name bundle: when materialising a class template
// instance, the bundle carries the synth TemplateId for the
// current spec (`vector<P, allocator<P>>` when instantiating
// `vector<T, Allocator>`) plus the keys that should trigger the
// substitution.
//
// Two key channels are needed because the resolver doesn't always
// pin `resolved_decl` on bare class-name references inside the
// body — when lookup returns both the class type Decl AND
// same-named ctor Decls (multi-ctor classes like `std::vector`),
// the resolver leaves the NameRef unbound. The two channels:
//
//   * `decls` — keyed by `Declaration*`. Covers the case where
//     the resolver did pin the NameRef (typically to a ctor Decl,
//     since class scope is walked first). Entries include the
//     primary class type Decl and each ctor Decl found in the
//     primary's class scope.
//
//   * `name` — the bare class name (`"vector"`). Used as a
//     fallback when `resolved_decl` is null. Gated on a type-
//     shape parent (`ReferenceType`, `PointerType`,
//     `QualifiedType`, `ArrayType`, `MemberPointerType`,
//     `FunctionType`, the type slot of `VarDecl` / `ParamDecl` /
//     `FieldDecl`) to avoid rewriting e.g. variable names that
//     happen to spell the same identifier.
struct Declaration;
struct Scope;
struct InjectedClassName {
    std::unordered_map<const Declaration*, const Node*> decls;
    std::string_view name;
    const Node* synth_template_id = nullptr;
    // The tree is a part of the class: its name at the head of `U::k` is this one, whatever
    // declaration (of the class template, or of its copy in an instance) it is pinned to.
    bool heads_by_name = false;
    // CB-75's `primary_class_scope` is GONE (C-2): the pin-drop rule no
    // longer needs an anchor scope handed in from the caller, because it
    // asks `scope_inside_template(decl->owning_scope)` — the same
    // question for every scope of the template, not just the primary's
    // class body, and answerable for a FUNCTION template too (where this
    // struct was never populated at all).
};
using InjectedClassNameMap = InjectedClassName;

// Side-table for parameter packs. A pack name binds to a *list* of
// AST subtrees; `substitute` expands a `PackExpansion(pattern)`
// containing references to this name into N copies of the pattern
// with each element substituted in turn. Single-value mappings stay
// in the regular `SubstitutionMap`; only pack names land here.
//
// Like `SubstitutionMap`, pointer values are borrowed — the caller
// (typically `deduce_template_args` or the partial-spec matcher)
// owns the underlying nodes.
using SubstitutionPackMap =
    std::unordered_map<std::string_view, std::vector<const Node*>>;

// Result of one substitution pass.  Always carries a tree (so the
// caller can dump the ill-formed shape for diagnostics), and a
// success flag that the slice-6 SFINAE pruner consults.
//
// `ok = false` means the substituted tree contains a shape that
// can't be valid C++ — today, a `QualifiedName` whose first part is
// not a name-like node (i.e. a template parameter was substituted
// into a qualifier slot with a type that doesn't have member
// lookup).
struct SubstitutionResult {
    NodePtr tree;
    bool ok = true;
};

// Deep-copy `subtree` with every node `n` for which
// `n.is_dependent && n.kind == NameRef && mapping.count(n.text)` replaced
// by a fresh deep-copy of `mapping[n.text]`. Other nodes are copied
// verbatim (kind, payload, locations, and the `is_dependent` flag).
// The original `subtree` is never mutated.
//
// Substitution is purely structural. The resulting subtree carries the
// original NameRef.text spellings for non-substituted names and inherits
// the source locations from `subtree` for the frame and from the
// mapping target for each replacement. Re-binding to fresh
// declarations / scopes is slice-4 territory.
//
// SFINAE detection (slice 6): the walker flips `ok = false` when a
// substitution produces an ill-formed `QualifiedName`. The full tree
// is still returned so consumers can inspect the failure shape.
SubstitutionResult substitute(const Node& subtree, const SubstitutionMap& mapping,
                               const target::TargetInfo& ti);

// Pack-aware overload. `pack_mapping` provides bindings for any
// parameter-pack names referenced via `PackExpansion(NameRef)` in
// the subtree. Where a `PackExpansion(pattern)` is encountered, the
// pattern is duplicated once per pack element with the pack-name
// substituted in turn. Non-pack substitutions use `mapping` as
// before. The two maps don't share keys.
SubstitutionResult substitute(const Node& subtree,
                                const SubstitutionMap& mapping,
                                const SubstitutionPackMap& pack_mapping,
                                const target::TargetInfo& ti);

// Injected-class-name-aware overload. When `injected` is non-
// empty, the walker also replaces bare NameRef references whose
// `resolved_decl` matches a key in the map with a deep-copy of the
// mapped TemplateId — implementing [class.pre]/2's "the class-name
// is also inserted into the scope of the class itself" at
// instantiation time. References sitting in a TemplateId's head
// slot are not rewritten (would yield `T<args><args>`); ctor /
// dtor name slots aren't either because the resolver leaves their
// NameRef without a resolved_decl.
SubstitutionResult substitute(const Node& subtree,
                                const SubstitutionMap& mapping,
                                const SubstitutionPackMap& pack_mapping,
                                const InjectedClassNameMap& injected,
                                const target::TargetInfo& ti);

namespace semantics {

// [dcl.fct]/5: the type of a function has its parameters' types adjusted, an
// array of `T` and a function to pointers, and without their top-level cv, so
// `int(const int, int[3])` is `int(int, int*)`. (The const of a name stays:
// the name may be an array's.) A type-id's parameters have no other use.
void adjust_function_type_parameters(Node& fn);

}  // namespace semantics
