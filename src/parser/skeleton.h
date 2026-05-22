#pragma once

#include "parser/ast.h"

// Hybrid-parser skeleton pass.
//
// Runs AFTER pre-fold (paren/bracket/block balanced) and BEFORE the
// rule-rewriting engine. Walks the tree top-down, dispatching on the
// first token of each decl-scope position to the appropriate
// `*_logic::try_match` extracted detection function.
//
// Properties:
// - Purely additive: anything not recognised passes through to the
//   rule engine unchanged. Correctness is guaranteed by the rule
//   engine; the skeleton is opportunistic.
// - Recursive descent into NamespaceBody / ClassBody / TemplateDecl's
//   wrapped body so nested declarations also fast-path.
// - No fixpoint, no priority-restart. Each position is decided once
//   based on leading-token dispatch.
//
// Disabled by `ParserOptions::force_pure_rules = true` for CI
// validation. See `plan/parser/hybrid-parser.md`.
void run_skeleton_pass(Node& root);
