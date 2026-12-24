#pragma once

struct Node;

namespace semantics {

// Post-parse rescue pass for shapes the priority-driven parser
// doesn't currently fold when a downstream-essential rule fires
// LATE in the fixpoint — too late for higher-priority bounded
// rules to re-trigger via the dirty-window propagation.
//
// Specifically, when `template-id-typed` (unbounded) fires at
// position 0 of a Block after `splice-expr` / `template-splice`
// have rewritten the head, the propagate's window calculation
// degenerates (floor=0, hi=min(scan_pos=0, fc) collapses to 0)
// and the orphan `[TemplateId, NameRef, ;]` / `[TemplateId,
// ParenExpr]` patterns sit in the Block's children with no rule
// catching them.
//
// This pass walks every container (Block / Root / NamespaceBody
// / ClassBody / ArgList / ParenGroup) and rewrites the two
// patterns directly:
//
//   [TemplateId, NameRef, TokenPunct(;)]  -> [VarDecl(TemplateId, NameRef)]
//   [TemplateId, ParenExpr]               -> [CallExpr(TemplateId, ArgList(...))]
//   [TemplateId, ParenGroup-empty]        -> [CallExpr(TemplateId, ArgList())]
//
// The same pass also undoes ONE parser mis-fold that needs scope
// information the rules don't have (#230): `is_type_kind` treats a
// bare NameRef as a type, so `a * b;` / `a & b;` fold into
// `VarDecl(PointerType(NameRef a), NameRef b)` — a declaration of
// `b` as a pointer to type `a`. When both names were already
// declared as VALUES further up the AST, the declaration reading is
// impossible and the statement is rewritten back into the binary
// operator that was spelled.
//
// And a second one of the same family (#2750): `f(*p)() = 4;` folds
// into `VarDecl(PointerType(FunctionType(NameRef f, ParamList)),
// NameRef p, 4)` — a declaration of `p` — whatever `f` is. In a Block,
// when `f` was declared as a function or variable on the way down AND
// no declaration anywhere in the TU names `f` a type, the statement is
// rewritten back into the call-and-assign `f(*p)() = 4` it spells.
//
// Also stamps explicit class-instantiation definitions at namespace scope;
// the sibling keyword spelling is consumed here, not reinterpreted in IR.
//
// Runs AFTER parse but BEFORE `build_scopes`, so the rescued
// nodes participate in normal scope binding and resolution.
void parser_rescue(Node& root);

// [dcl.fct]/5: the type of a function has its parameters' types adjusted, an
// array of `T` and a function to pointers, and without their top-level cv, so
// `int(const int, int[3])` is `int(int, int*)`. (The const of a name stays:
// the name may be an array's.) A type-id's parameters have no other use.
void adjust_function_type_parameters(Node& fn);

}  // namespace semantics
