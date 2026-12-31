#pragma once

#include <cstddef>

class Diagnostics;
class SymbolTable;
struct Node;
class InstanceRegistry;

// Walks the AST with a current-scope cursor and rewrites Ambiguous nodes
// in place when lookup finds enough information to commit to one of the
// alternatives. Lenient: unresolved names leave the Ambiguous untouched.
//
// The shape this resolver knows about is the one step 4 emits: an
// `Ambiguous` whose first child is `CastExpr(NameRef/QualifiedName, …)`
// and second child is `BinaryOp(*|&, ParenExpr(NameRef/QualifiedName), …)`.
// Other Ambiguous shapes (none today) need their own pattern entries.
void resolve_ambiguous(SymbolTable& st, Node& root);

// Slice 2 — walk the resolved AST and set `Node::is_dependent` on
// every `NameRef` (or `QualifiedName` whose first part is a
// TemplateParam) that lookup resolves to a declaration with
// `is_dependent`. Substitution / instantiation use this marker to
// find what to rewrite without re-doing lookups. With `ambiguous_names` a name
// that using-directives find in two namespaces as two entities is an error.
void mark_dependent_names(SymbolTable& st, Node& root, Diagnostics* ambiguous_names = nullptr);

// Slice 2.5 — run `mark_dependent_names` on the TU root AND every
// non-pruned instance body in `registry`. `materialize_one` already
// does a single pass per instance at materialisation time, but
// references to *other* instances (e.g.
// `allocator_traits<allocator<int>>::allocate` inside
// `vector<int, allocator<int>>`) only become resolvable once both
// have landed. The bare-root variant above only sees the TU AST and
// misses the second half.
void mark_dependent_names_with_instances(SymbolTable& st, Node& root,
                                          InstanceRegistry& registry);

// Is `H<int>::b<char>`, `b` a variable template of some class, still written
// in `n`? The class may have become an instance after this body did.
bool names_member_variable_template(const Node& n, const SymbolTable& st);

// #2124 — the instance half of the above, restricted to the registry
// entries at index >= `from` (an instance born at LOWERING time, after
// the pipeline's own passes ran).
void mark_dependent_names_in_registry_tail(SymbolTable& st,
                                           InstanceRegistry& registry,
                                           std::size_t from);
