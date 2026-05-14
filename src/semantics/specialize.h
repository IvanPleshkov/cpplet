#pragma once

#include "semantics/substitute.h"

#include <memory>
#include <vector>

class SymbolTable;
struct Declaration;
struct Node;

// Result of specialisation selection. `spec` is the picked
// Declaration (explicit or partial spec). For explicit specs,
// `spec_mapping` is empty — the spec body is already concrete.
// For partial specs, `spec_mapping` holds the bindings the matcher
// deduced from the spec's pattern, to be applied to the spec body
// during materialisation. `mapping_storage` keeps the deep-copied
// subtrees referenced by the mapping alive.
struct SpecMatch {
    Declaration* spec = nullptr;
    SubstitutionMap spec_mapping;
    std::vector<NodePtr> mapping_storage;
};

// Specialisation selection — given a primary template Declaration
// and the substitution map produced by deduction-or-explicit-args
// against the primary, find the best matching specialisation (if
// any).
//
// Match rules:
//   - Explicit spec (zero template params): each spec arg must be
//     type-equal to the requested arg via `types_equal`.
//   - Partial spec (≥1 template params): each spec arg pattern is
//     run through `deduce_pattern` against the requested arg using
//     the spec's own param names as deducible. All positions must
//     succeed.
//
// When multiple specs match, the unique most-specialised wins via
// `patterns_more_specialized` ([temp.class.order]). If no unique
// winner exists the match is ambiguous and the function returns an
// empty SpecMatch (matching nothing is the safe degraded result;
// in real C++ this should be a diagnostic, but the parser-level
// build leaves it tacit).
SpecMatch select_specialization(const SymbolTable& st,
                                 const Declaration& primary,
                                 const SubstitutionMap& mapping);
