#pragma once

class SymbolTable;
struct Node;

namespace semantics {

// Class-template argument deduction for aggregate templates whose
// public shape is `template<class T, size_t N> struct C { T elems[N]; … };`
// (std::array is the canonical case). When a VarDecl has type =
// `NameRef` / `QualifiedName` pointing at such a primary AND init =
// `InitList{e0, e1, …}`, this pass deduces `T = infer_type(e0)` and
// `N = element-count`, then rewrites the VarDecl's type slot to a
// fully-formed `TemplateId(head, TemplateArgList(T, N))`. The normal
// instantiation pipeline materialises the concrete class instance from
// there.
//
// Idempotent: no-op when the type slot is already a `TemplateId`, when
// the class doesn't match the single-array-field shape, when the init
// isn't an InitList, or when the first element's type can't be
// inferred. Other CTAD shapes (explicit deduction guides, non-aggregate
// constructor-derived guides) are out of scope here.
void apply_ctad(SymbolTable& st, Node& root);

}  // namespace semantics
