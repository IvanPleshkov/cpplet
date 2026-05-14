#pragma once

struct Node;
class SymbolTable;

// C++20 abbreviated function templates: `void f(auto x)` desugars to
// `template<typename __auto_0> void f(__auto_0 x)`, and
// `void f(Concept auto x)` adds an implicit `Concept<__auto_0>`
// constraint. This pass walks the AST and rewrites every FuncDef /
// FuncDecl that has at least one `auto`-typed parameter:
//
//   - Each `auto` param gets a fresh synthetic template-parameter
//     name (`__auto_0`, `__auto_1`, …) per function.
//   - The param's type slot is rewritten from `BuiltinType auto`
//     (or `ConstrainedAutoType`) to a NameRef of the synth name,
//     marked dependent so substitute treats it as a template
//     parameter.
//   - The function is wrapped in a fresh `TemplateDecl` (or, when
//     already templated, has the synth params appended to the
//     existing `TemplateParamList`).
//   - For each `Concept auto` param a synth `Concept<__auto_N>`
//     atomic constraint is appended to the function's
//     `RequiresClause` (created on demand).
//
// Runs before `build_scopes` so the standard template-decl scope-
// building machinery sees the rewritten AST and treats the function
// as an ordinary template.
void abbreviate_function_templates(SymbolTable& st, Node& root);
