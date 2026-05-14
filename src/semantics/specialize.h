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
    // Bindings for the spec's own pack template parameter, if any.
    // Used when the spec's `specialization_args` contains a
    // `PackExpansion` and matching collected middle args into the
    // pack. `substitute` consumes this side-table during
    // materialisation.
    SubstitutionPackMap spec_pack_mapping;
    std::vector<NodePtr> mapping_storage;
};

// Specialisation selection — given a primary template Declaration
// and the args the user wrote (or the synthesised canonical args
// after deduction), find the best matching specialisation if any.
//
// Match rules per spec:
//   - Explicit spec (zero template params): each spec arg must be
//     type-equal to the requested arg via `types_equal`.
//   - Partial spec (≥1 template params): each spec-arg pattern is
//     run through `deduce_pattern`/pack-aware split against the
//     requested args. The spec pattern may contain a
//     `PackExpansion` at any position; head args bind to spec's
//     fixed-head positions, tail args bind to fixed-tail, and the
//     middle args bind into the spec's pack mapping.
//
// When multiple specs match, the unique most-specialised wins via
// `patterns_more_specialized`. If no unique winner → empty result.
SpecMatch select_specialization(const SymbolTable& st,
                                 const Declaration& primary,
                                 const std::vector<const Node*>& requested_args);
