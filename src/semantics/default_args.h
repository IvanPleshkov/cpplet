#pragma once

#include "parser/ast.h"
#include "semantics/substitute.h"

#include <memory>
#include <utility>

// ONE filler for a template parameter's DEFAULT argument (#1375,
// consolidation D — "one predicate, N copies").
//
// A default argument is not a finished tree: per [temp.param]/15 it is
// substituted with the bindings built for the EARLIER parameters of the
// same list before it is bound (`template <class T, class U = T>` used as
// `X<char>` binds `U` to `char`, not to the parameter name `T`). Both
// default-filling paths need exactly that, and both need the substituted
// tree to be OWNED by someone (a `SubstitutionMap` holds non-owning
// `const Node*`):
//
//   * request time — instantiate_keys.cpp's `build_mapping`, which appends the
//     filled arg to the use-site TemplateId's own TemplateArgList (the
//     arg list becomes the home) and treats a failed substitution as a
//     failed mapping;
//   * fold time — fold_variable_templates.cpp's `build_mapping`, which
//     parks the filled arg in the caller's `owned_defaults` vector (#1341)
//     and falls back to the as-written default when substitution fails.
//
// Those two differences are the CALLERS' policy and stay at the call
// sites; what is shared — substitute against the bindings so far, pin the
// locations, hand back an owned tree — is this function. `pack_bindings`
// is null on the fold path (it has no pack map at this point) and selects
// the pack-aware `substitute` overload when present. Returns null when
// substitution fails or yields nothing; the caller decides what that means.
//
// NOT part of the core, deliberately:
//   * the request path's use-site MUTATION (the CB-120 `is_default_filled`
//     marker, the CB-167 strip set, `is_default_filled_arg`) — the fold
//     path replaces the use site instead of mutating it;
//   * the request path's `reduce_typename_member_aliases` /
//     `try_reduce_qname_member` pass over the filled tree, which needs a
//     non-const `SymbolTable&` the fold path does not have (its
//     `TargetMaps::st` is a `const SymbolTable*`) — see #1374;
//   * the engine's `Defaults::Fill` (canonical_name.cpp, #1049 A4), which
//     is a SPELLING contract over an ALREADY-filled arg list, not a
//     mapping builder.
inline NodePtr fill_default_arg(const Node& default_node,
                                const SubstitutionMap& bindings,
                                const SubstitutionPackMap* pack_bindings,
                                const Node& loc_from,
                                const target::TargetInfo& ti) {
    SubstitutionResult sub =
        pack_bindings ? substitute(default_node, bindings, *pack_bindings, ti)
                      : substitute(default_node, bindings, ti);
    if (!sub.ok || !sub.tree) return nullptr;
    sub.tree->start_loc = loc_from.start_loc;
    sub.tree->end_loc = loc_from.end_loc;
    return std::move(sub.tree);
}
