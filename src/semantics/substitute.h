#pragma once

#include <memory>
#include <string_view>
#include <unordered_map>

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
NodePtr substitute(const Node& subtree, const SubstitutionMap& mapping);
