#pragma once

struct Node;

// #2300 T7d-1 — P2741 ([dcl.pre]/12): the message of `static_assert(c, M)`
// that is not a string literal is the character range `M.data()` …
// `M.data() + M.size()`, for ANY type with those members. This AST pass
// rewrites the message to
//
//   __cpplet_static_assert_message((M).data(), (M).size())
//
// (a compiler builtin, scope_builder.cpp), so the two member calls are
// resolved like any other and the interpreter copies the characters while
// the full-expression keeps M's temporaries alive. It replaces the
// executor's reading of std::string by member NAME (`_data` / `_size`,
// target-abi.md §6 V8). A string-literal message keeps its fast path.
//
// Runs before `build_scopes`, with the other pre-scope desugars.
void desugar_static_assert_messages(Node& root);
