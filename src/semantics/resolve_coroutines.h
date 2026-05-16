#pragma once

class Diagnostics;
struct Node;
class SymbolTable;

// B3 Tier 0 — coroutine promise-type resolution + validity gates.
//
// Two responsibilities, glued together so a coroutine pipeline can
// call one function:
//
// 1. **Promise-type resolution** per [dcl.fct.def.coroutine]/3:
//    `coroutine_traits<R, Args…>::promise_type`. In the absence of
//    a user specialisation of `coroutine_traits`, this collapses to
//    `R::promise_type` via the trait's primary template's
//    `using promise_type = typename R::promise_type;`. Stores the
//    resolved type node on the function's
//    `Declaration::promise_type_node`. Failure leaves it null.
//
//    Strategy (cheap path, covers everything user code typically
//    writes):
//      a. Read the function's return-type slot.
//      b. Strip top-level references / cv-qualifiers — `Task&` /
//         `const Task` still names a promise via `Task::promise_type`.
//      c. Resolve the class Declaration (cached `resolved_decl`
//         first, then ordinary lookup).
//      d. Look up `promise_type` in the class's `introduced_scope`.
//      e. Build a `QualifiedName(R, promise_type)` and store it.
//
// 2. **Validity gates** per [stmt.return.coroutine]:
//    a coroutine shall not contain a `return` statement. We walk
//    the body (excluding nested lambdas) looking for `ReturnStmt`
//    and emit an Error if any is found. Diagnostic points at the
//    offending return statement, with a note at the function's
//    declaration.
//
// Runs after `instantiate_all` so template return types are
// concrete and class scopes are populated. Earlier pipelines
// (dump_symbols) call it after build_scopes — promise resolution
// works for non-template return types at that stage.
void resolve_coroutine_promise_types(SymbolTable& st, Node& root,
                                       Diagnostics& diag);
