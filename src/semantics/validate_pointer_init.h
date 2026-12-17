#pragma once

struct Node;
struct Scope;
class SymbolTable;
class Diagnostics;

// Pointer-conversion diagnostics (#576). Walks the AST after
// build_scopes and rejects an initialisation / assignment that binds a
// pointer to an object pointer of an unrelated type — the laxness class
// that let `T** tm = _map;` (a `ChunkPtr*` member) sit in std/ for a
// year (#342):
//
//   struct W { int* p; };
//   W w; W* wp = &w;
//   int** t = wp;        // error: 'W*' does not convert to 'int**'
//   W* back = t;         // error: 'int**' does not convert to 'W*'
//
// One-sided by construction — the pass speaks only when BOTH sides spell
// out to a fully pinned-down object-pointer type, and stays silent about
// everything else (SILENCE IS NOT VALIDITY):
//
//   * a side must be a bare identifier that ordinary lookup pins to
//     exactly one non-dependent variable or parameter, or `&` applied to
//     such an identifier, or an ordinary string literal (including its
//     encoding prefix, #2327). Parentheses preserve these readings.
//     User-defined literals, casts, calls, member chains, `this` and
//     everything dependent are skipped;
//   * its declared type must peel — behind any number of cv-qualifiers —
//     to N pointer levels over either a builtin type or a bare
//     identifier naming exactly one non-template, non-dependent class
//     *definition*. References, arrays, function types, member pointers,
//     template-ids, aliases, enums and `auto` all fail this;
//   * both sides must reach pointer depth >= 1, and neither base may be
//     `void` (`void*` converts both ways in one direction each, and the
//     pass does not track which);
//   * two class bases related by inheritance in EITHER direction are
//     treated as convertible, and a class whose base list cannot be
//     fully resolved suppresses the check outright.
//
// The literal/parenthesized-operand extension to calls requires every
// argument to be provably free of ADL contributions: ordinary lookup
// alone has not selected an overload.
//
// The walk never descends into a TemplateDecl, so no dependent context
// is judged. Coverage is partial, but a diagnostic implies a genuinely
// ill-formed program.
void validate_pointer_init(SymbolTable& st, Diagnostics& diag, Node& root);

// The argument `n` of a call written at `s` provably adds no associated
// namespace or class to argument-dependent lookup ([basic.lookup.argdep]/3):
// a literal without a ud-suffix, or a pinned operand (an identifier, its
// address, a string literal) whose spelled type is a builtin or a pointer
// to one. A class, an enum, an alias, a template-id or anything unknown
// is false — so a caller that judges a call from ordinary lookup alone
// must defer unless every argument passes. Shared by #2327 and #1896.
bool argument_cannot_add_adl(SymbolTable& st, const Node& n, Scope* s);
