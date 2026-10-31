// Execution-ladder probe — the semantics front (scope building).
// Entry point exercised: build_scopes(SymbolTable&, const Node&) on a real
// parse tree, so the whole front half of the pipeline runs in one program:
// TokenLexer::run() on hand-built PreprocessedTokens (phase 7) →
// parse_tokens_spike() (the rule-rewriting fixpoint) → build_scopes(), which
// drags in lookup.cpp / canonical_name.cpp / scope.cpp.
// The lexeme strings are named locals so they OUTLIVE the string_views the
// PreprocessedTokens hold (as p7 does).
// Expected exit: 42 (50,51,... name the failing assert).
// Merged with: src/parser/**.cpp, src/semantics/scope_builder.cpp and its
//              link closure, src/lexer/token_lexer.cpp, diagnostics.
#include "diagnostics/diagnostics.h"
#include "lexer/token_lexer.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "preprocessor/preprocessed_token.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"
#include <iostream>
#include <string>
#include <vector>
#include "target/target.h"

// The source this probe hand-builds a token stream for (31 tokens):
//
//     namespace N { int g; }
//     struct S { int m; void f(); };
//     int fn(int p) { int b; }
//
// One shape per scope_builder arm that matters: a namespace with a
// variable, a class with a data member and a method, a free function with
// a parameter and a block-local.

static std::size_t count_scopes(const Scope& s) {
    std::size_t n = 1;
    for (const Scope* c : s.children) n += count_scopes(*c);
    return n;
}

// One declaration named `name` declared DIRECTLY in `s`, else null.
static Declaration* direct(const Scope& s, std::string_view name) {
    const std::vector<Declaration*>* v = s.find_direct(name);
    if (!v || v->empty()) return nullptr;
    return (*v)[0];
}

// One declaration named `name` anywhere at or below `s`, else null.
static Declaration* deep(const Scope& s, std::string_view name) {
    Declaration* d = direct(s, name);
    if (d) return d;
    for (const Scope* c : s.children) {
        d = deep(*c, name);
        if (d) return d;
    }
    return nullptr;
}

int main() {
    // Named storage for every distinct lexeme — the tokens hold views.
    std::string kw_namespace = "namespace", kw_struct = "struct";
    std::string kw_int = "int", kw_void = "void";
    std::string id_N = "N", id_g = "g", id_S = "S", id_m = "m";
    std::string id_f = "f", id_fn = "fn", id_p = "p", id_b = "b";
    std::string p_lbrace = "{", p_rbrace = "}", p_semi = ";";
    std::string p_lparen = "(", p_rparen = ")";
    std::string path = "<probe>";

    std::vector<PreprocessedToken> in;
    PreprocessedToken t;
    const PreprocessedTokenKind ID = PreprocessedTokenKind::Identifier;
    const PreprocessedTokenKind PU = PreprocessedTokenKind::Punctuator;
    // namespace N { int g ; }
    t.kind = ID; t.lexeme = kw_namespace; in.push_back(t);
    t.kind = ID; t.lexeme = id_N;         in.push_back(t);
    t.kind = PU; t.lexeme = p_lbrace;     in.push_back(t);
    t.kind = ID; t.lexeme = kw_int;       in.push_back(t);
    t.kind = ID; t.lexeme = id_g;         in.push_back(t);
    t.kind = PU; t.lexeme = p_semi;       in.push_back(t);
    t.kind = PU; t.lexeme = p_rbrace;     in.push_back(t);
    // struct S { int m ; void f ( ) ; } ;
    t.kind = ID; t.lexeme = kw_struct;    in.push_back(t);
    t.kind = ID; t.lexeme = id_S;         in.push_back(t);
    t.kind = PU; t.lexeme = p_lbrace;     in.push_back(t);
    t.kind = ID; t.lexeme = kw_int;       in.push_back(t);
    t.kind = ID; t.lexeme = id_m;         in.push_back(t);
    t.kind = PU; t.lexeme = p_semi;       in.push_back(t);
    t.kind = ID; t.lexeme = kw_void;      in.push_back(t);
    t.kind = ID; t.lexeme = id_f;         in.push_back(t);
    t.kind = PU; t.lexeme = p_lparen;     in.push_back(t);
    t.kind = PU; t.lexeme = p_rparen;     in.push_back(t);
    t.kind = PU; t.lexeme = p_semi;       in.push_back(t);
    t.kind = PU; t.lexeme = p_rbrace;     in.push_back(t);
    t.kind = PU; t.lexeme = p_semi;       in.push_back(t);
    // int fn ( int p ) { int b ; }
    t.kind = ID; t.lexeme = kw_int;       in.push_back(t);
    t.kind = ID; t.lexeme = id_fn;        in.push_back(t);
    t.kind = PU; t.lexeme = p_lparen;     in.push_back(t);
    t.kind = ID; t.lexeme = kw_int;       in.push_back(t);
    t.kind = ID; t.lexeme = id_p;         in.push_back(t);
    t.kind = PU; t.lexeme = p_rparen;     in.push_back(t);
    t.kind = PU; t.lexeme = p_lbrace;     in.push_back(t);
    t.kind = ID; t.lexeme = kw_int;       in.push_back(t);
    t.kind = ID; t.lexeme = id_b;         in.push_back(t);
    t.kind = PU; t.lexeme = p_semi;       in.push_back(t);
    t.kind = PU; t.lexeme = p_rbrace;     in.push_back(t);
    t.kind = PreprocessedTokenKind::EndOfFile; t.lexeme = std::string_view();
    in.push_back(t);

    Diagnostics d;
    TokenLexer lx(d, path);
    std::vector<Token> toks = lx.run(in);
    if (d.has_errors()) return 50;              // 50: phase 7 rejected the stream
    if (toks.empty()) return 51;                // 51: phase 7 produced nothing

    ParserOptions opts;
    opts.diagnostics = &d;
    NodePtr root = parse_tokens_spike(toks, opts);
    if (!root) return 52;                       // 52: the parser returned no tree
    if (root->children.size() < 3) return 53;   // 53: fewer than 3 top-level decls

    SymbolTable st(target::default_target());
    build_scopes(st, *root);
    const Scope& g = st.root();

    Declaration* dn = direct(g, "N");
    if (!dn) return 54;                                    // 54: namespace N unregistered
    if (dn->kind != DeclKind::Namespace) return 55;        // 55: N is not a Namespace
    if (!dn->introduced_scope) return 56;                  // 56: N opened no scope
    Declaration* dg = direct(*dn->introduced_scope, "g");
    if (!dg) return 57;                                    // 57: N::g unregistered
    if (dg->kind != DeclKind::Variable) return 58;         // 58: N::g is not a Variable

    Declaration* ds = direct(g, "S");
    if (!ds) return 59;                                    // 59: struct S unregistered
    if (ds->kind != DeclKind::Type) return 60;             // 60: S is not a Type
    if (!ds->introduced_scope) return 61;                  // 61: S opened no class scope
    if (ds->introduced_scope->kind != ScopeKind::Class) return 62;  // 62: S's scope isn't Class
    Declaration* dm = direct(*ds->introduced_scope, "m");
    if (!dm) return 63;                                    // 63: member S::m unregistered
    if (dm->kind != DeclKind::Variable) return 64;         // 64: S::m is not a Variable
    Declaration* df = direct(*ds->introduced_scope, "f");
    if (!df) return 65;                                    // 65: method S::f unregistered
    if (df->kind != DeclKind::Function) return 66;         // 66: S::f is not a Function

    Declaration* dfn = direct(g, "fn");
    if (!dfn) return 67;                                   // 67: function fn unregistered
    if (dfn->kind != DeclKind::Function) return 68;        // 68: fn is not a Function
    if (!dfn->introduced_scope) return 69;                 // 69: fn opened no scope
    if (dfn->introduced_scope->kind != ScopeKind::Function) return 70;  // 70: not a Function scope
    Declaration* dp = deep(*dfn->introduced_scope, "p");
    if (!dp) return 71;                                    // 71: parameter p unregistered
    if (dp->kind != DeclKind::Variable) return 72;         // 72: p is not a Variable
    Declaration* db = deep(*dfn->introduced_scope, "b");
    if (!db) return 73;                                    // 73: block-local b unregistered
    if (db->kind != DeclKind::Variable) return 74;         // 74: b is not a Variable

    std::cout << "kids=" << root->children.size()
              << " decls=" << st.all_decls().size()
              << " scopes=" << count_scopes(g)
              << " errs=" << (d.has_errors() ? 1 : 0) << "\n";
    return 42;
}
