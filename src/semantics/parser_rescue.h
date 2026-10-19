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
// Also stamps explicit class-instantiation definitions at namespace scope;
// the sibling keyword spelling is consumed here, not reinterpreted in IR.
//
// Runs AFTER parse but BEFORE `build_scopes`, so the rescued
// nodes participate in normal scope binding and resolution.
void parser_rescue(Node& root);

}  // namespace semantics
