#pragma once

#include "parser/ast.h"

// Hybrid-parser skeleton pass.
//
// Runs AFTER pre-fold (paren/bracket/block balanced) and BEFORE the
// rule-rewriting engine. Walks the tree bottom-up: at each container
// it recurses into all children first, then canonicalises leaves
// (TokenId→NameRef, type-kw → BuiltinType, literal wrapping),
// composes types (priority-first restart over composer rules), and
// at decl-scope (Root/NamespaceBody/ClassBody) folds decl shapes via
// `*_logic::try_match` extracted detection functions.
//
// Properties:
// - Purely additive: anything not recognised passes through to the
//   rule engine unchanged. Correctness is guaranteed by the rule
//   engine; the skeleton is opportunistic.
// - Composer pass uses priority-first restart to mirror the
//   rule-engine dispatcher's restart-zero semantics — critical for
//   CV-ordering and nested templates.
// - Decl-fold pass uses single-shot leading-token dispatch (no
//   fixpoint). Block is intentionally NOT a decl-scope because the
//   `T x(y)` var-vs-func ambiguity needs the dispatcher's priority
//   semantics to resolve correctly.
//
// See `plan/parser/hybrid-parser.md` for the full architecture.
void run_skeleton_pass(Node& root);
