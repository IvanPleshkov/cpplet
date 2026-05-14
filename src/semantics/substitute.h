#pragma once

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
SubstitutionResult substitute(const Node& subtree, const SubstitutionMap& mapping);

// Pack-aware overload. `pack_mapping` provides bindings for any
// parameter-pack names referenced via `PackExpansion(NameRef)` in
// the subtree. Where a `PackExpansion(pattern)` is encountered, the
// pattern is duplicated once per pack element with the pack-name
// substituted in turn. Non-pack substitutions use `mapping` as
// before. The two maps don't share keys.
SubstitutionResult substitute(const Node& subtree,
                                const SubstitutionMap& mapping,
                                const SubstitutionPackMap& pack_mapping);
