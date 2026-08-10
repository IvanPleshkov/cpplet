#pragma once

// Internal header shared between skeleton.cpp / skeleton_compose.cpp /
// skeleton_decls.cpp. Not intended for use outside the skeleton
// translation units.

#include "parser/ast.h"
#include "parser/rule.h"

namespace skel {

// ---- Run-scope counters ---------------------------------------------------
//
// Reset at the start of each run_skeleton_pass and reported when
// CPPLET_PARSER_STATS=1 is set. Defined in skeleton.cpp.
extern std::size_t g_matches;
extern std::size_t g_positions;
extern std::size_t g_canon;

// ---- Trace level ----------------------------------------------------------
//
// Set from `CPPLET_SKEL_TRACE` env var at the start of each
// run_skeleton_pass. Levels:
//   0 = off (default)
//   1 = trace every successful rule fire + each decl-scope walk
//   2 = also trace failed try_decl_at attempts (noisy on large input)
extern int g_trace_level;

// Trace helpers — emit to stderr. Inlined to keep the no-trace path
// (the common case) a single int compare + early-return.
void trace_walk_enter(const Node& parent);
void trace_apply_fire(const char* rule_name, const Node& parent,
                       std::size_t i, const Node* produced);
void trace_apply_skip(const char* rule_name, const Node& parent,
                       std::size_t i, const char* reason);
void trace_logic_fire(const char* logic_name, const Node& parent,
                       std::size_t i, const Node* produced);
void trace_decl_attempt(const Node& parent, std::size_t i, bool matched);

// ---- Generic dispatch helpers --------------------------------------------

// Try to fire `rule` at `parent.children[i]`. Pre-filters via
// accepts_first_kind / keyword_id / punct_id / parent_kind so we
// avoid the virtual apply() call on guaranteed-non-matches; mirrors
// the rule-engine dispatcher's kind-mask short-circuit. Commits the
// result into parent.children + handles trailing tokens. Increments
// g_canon on success. Defined in skeleton.cpp.
bool try_apply_at(const Rule& rule, Node& parent, std::size_t i);

// Splice a rule's `trailing` node back into `parent` right after a
// committed match at `i` that consumed `consumed` children. ONE
// spelling of the "reuse the first tombstone the commit just opened,
// otherwise insert" contract, shared by try_apply_at and the decl
// dispatch; the dispatcher keeps its own copy (driver.cpp) that this
// mirrors. Defined in skeleton.cpp.
void commit_trailing(Node& parent, std::size_t i, std::size_t consumed,
                      NodePtr trailing);

// Commit a *_logic::try_match result into parent.children. Used by
// the decl-dispatch path where we have the result struct directly
// rather than via Rule.apply(). `m` has the duck-typed shape
// `{ NodePtr node; std::size_t consumed; }`. Increments g_matches.
//
// `logic_name` is used only for tracing — pass a stable string
// literal like "func_def_logic" so the trace output identifies
// which *_logic fired.
template <class M>
void commit_match(Node& parent, std::size_t i, M& m,
                   const char* logic_name = "logic") {
    parent.children[i] = std::move(m.node);
    parent.children.refresh_kind(i);
    if (m.consumed > 1) {
        parent.children.erase_tomb_range(i + 1, i + m.consumed);
    }
    ++g_matches;
    trace_logic_fire(logic_name, parent, i, parent.children[i].get());
}

// ---- Compose pass (defined in skeleton_compose.cpp) ----------------------

// Canonicalise raw TokenX leaves at this container into typed nodes
// (NameRef, BuiltinType, literals, this_expr). Single forward pass —
// inlined keyword_id dispatch avoids per-rule virtual calls.
void compose_leaves_at_scope(Node& parent);

// Run type/name composer rules (qualified-type-const, qualified-name,
// template-disambiguator, typename-prefix, template-id-typed,
// member/pointer/reference/array-type, template-param-list, access-
// spec, operator-name) to fixpoint at this container. Priority-first
// restart matches the dispatcher's restart-zero semantics so
// CV-ordering and nested-template cases produce the right shape.
void compose_types_at_scope(Node& parent);

// ---- Decl dispatch (defined in skeleton_decls.cpp) -----------------------

// At an alive position in a decl-scope (Root / NamespaceBody)
// container, try to fold a declaration shape. Dispatches by leading-
// token kind/keyword:
//   - TokenKw(namespace|inline|class|struct|union|enum|using|typedef|
//     concept|static_assert|template) → corresponding *_logic
//   - is_type_kind leading → func_def / func_decl / var_decl / multi_decl
// Returns true if a fold committed at position `i`.
bool try_decl_at(Node& parent, std::size_t i);

// Like try_decl_at but inside a ClassBody — also attempts
// ctor_def / ctor_decl rules on NameRef-leading shapes.
bool try_class_member_at(Node& parent, std::size_t i);

}  // namespace skel
