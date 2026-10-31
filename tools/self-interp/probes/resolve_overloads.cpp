// Execution-ladder probe — the resolve segment (overload resolution).
// Entry points exercised, in run_pipeline's own order, on a real parse
// tree: TokenLexer::run() on hand-built PreprocessedTokens (phase 7) →
// parse_tokens_spike() → build_scopes() → resolve_ambiguous() →
// mark_dependent_names() → resolve_overloads() (hop 0 of the fixpoint),
// so the semantics front AND the overload resolver run in one program:
// pick_best, the ranker, infer_type on the arguments, the InstanceRegistry.
// The lexeme strings are named locals so they OUTLIVE the string_views the
// PreprocessedTokens hold (as p7 and scopes do).
// Expected exit: 42 (50,51,... name the failing assert).
// Merged with: the scopes rung's TU set (src/parser/**, the semantics
//              front's link closure) plus resolve_overloads's own closure.
#include "diagnostics/diagnostics.h"
#include "lexer/token_lexer.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "preprocessor/preprocessed_token.h"
#include "semantics/declaration.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"
#include "semantics/resolver.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"
#include <iostream>
#include <string>
#include <vector>
#include "target/target.h"

// The source this probe hand-builds a token stream for (38 tokens):
//
//     int f(int p) { return 1; }
//     int f(double p) { return 2; }
//     int g() { return f(1) + f(2.5); }
//
// Two overloads that differ only in a parameter's builtin type and one
// caller that must pin EACH call to a different one: `f(1)` to `f(int)`
// (exact match beats a conversion) and `f(2.5)` to `f(double)`.

// Every CallExpr at or below `n`, in tree order.
static void collect_calls(const Node& n, std::vector<const Node*>& out) {
    if (n.kind == NodeKind::CallExpr) out.push_back(&n);
    for (const NodePtr& c : n.children)
        if (c) collect_calls(*c, out);
}

// The Declaration a call was pinned to: resolve_overloads sets
// `resolved_decl` on the CallExpr or on its callee NameRef.
static const Declaration* pin_of(const Node& call) {
    if (call.resolved_decl) return call.resolved_decl;
    if (!call.children.empty() && call.children[0])
        return call.children[0]->resolved_decl;
    return nullptr;
}

int main() {
    // Named storage for every distinct lexeme — the tokens hold views.
    std::string kw_int = "int", kw_double = "double", kw_return = "return";
    std::string id_f = "f", id_g = "g", id_p = "p";
    std::string n_1 = "1", n_2 = "2", n_25 = "2.5";
    std::string p_lbrace = "{", p_rbrace = "}", p_semi = ";";
    std::string p_lparen = "(", p_rparen = ")", p_plus = "+";
    std::string path = "<probe>";

    std::vector<PreprocessedToken> in;
    PreprocessedToken t;
    const PreprocessedTokenKind ID = PreprocessedTokenKind::Identifier;
    const PreprocessedTokenKind PU = PreprocessedTokenKind::Punctuator;
    const PreprocessedTokenKind NU = PreprocessedTokenKind::PreprocessingNumber;
    // int f ( int p ) { return 1 ; }
    t.kind = ID; t.lexeme = kw_int;     in.push_back(t);
    t.kind = ID; t.lexeme = id_f;       in.push_back(t);
    t.kind = PU; t.lexeme = p_lparen;   in.push_back(t);
    t.kind = ID; t.lexeme = kw_int;     in.push_back(t);
    t.kind = ID; t.lexeme = id_p;       in.push_back(t);
    t.kind = PU; t.lexeme = p_rparen;   in.push_back(t);
    t.kind = PU; t.lexeme = p_lbrace;   in.push_back(t);
    t.kind = ID; t.lexeme = kw_return;  in.push_back(t);
    t.kind = NU; t.lexeme = n_1;        in.push_back(t);
    t.kind = PU; t.lexeme = p_semi;     in.push_back(t);
    t.kind = PU; t.lexeme = p_rbrace;   in.push_back(t);
    // int f ( double p ) { return 2 ; }
    t.kind = ID; t.lexeme = kw_int;     in.push_back(t);
    t.kind = ID; t.lexeme = id_f;       in.push_back(t);
    t.kind = PU; t.lexeme = p_lparen;   in.push_back(t);
    t.kind = ID; t.lexeme = kw_double;  in.push_back(t);
    t.kind = ID; t.lexeme = id_p;       in.push_back(t);
    t.kind = PU; t.lexeme = p_rparen;   in.push_back(t);
    t.kind = PU; t.lexeme = p_lbrace;   in.push_back(t);
    t.kind = ID; t.lexeme = kw_return;  in.push_back(t);
    t.kind = NU; t.lexeme = n_2;        in.push_back(t);
    t.kind = PU; t.lexeme = p_semi;     in.push_back(t);
    t.kind = PU; t.lexeme = p_rbrace;   in.push_back(t);
    // int g ( ) { return f ( 1 ) + f ( 2.5 ) ; }
    t.kind = ID; t.lexeme = kw_int;     in.push_back(t);
    t.kind = ID; t.lexeme = id_g;       in.push_back(t);
    t.kind = PU; t.lexeme = p_lparen;   in.push_back(t);
    t.kind = PU; t.lexeme = p_rparen;   in.push_back(t);
    t.kind = PU; t.lexeme = p_lbrace;   in.push_back(t);
    t.kind = ID; t.lexeme = kw_return;  in.push_back(t);
    t.kind = ID; t.lexeme = id_f;       in.push_back(t);
    t.kind = PU; t.lexeme = p_lparen;   in.push_back(t);
    t.kind = NU; t.lexeme = n_1;        in.push_back(t);
    t.kind = PU; t.lexeme = p_rparen;   in.push_back(t);
    t.kind = PU; t.lexeme = p_plus;     in.push_back(t);
    t.kind = ID; t.lexeme = id_f;       in.push_back(t);
    t.kind = PU; t.lexeme = p_lparen;   in.push_back(t);
    t.kind = NU; t.lexeme = n_25;       in.push_back(t);
    t.kind = PU; t.lexeme = p_rparen;   in.push_back(t);
    t.kind = PU; t.lexeme = p_semi;     in.push_back(t);
    t.kind = PU; t.lexeme = p_rbrace;   in.push_back(t);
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

    const std::vector<Declaration*>* fs = g.find_direct("f");
    if (!fs) return 54;                                    // 54: f unregistered
    if (fs->size() != 2) return 55;                        // 55: not exactly 2 overloads of f
    const Declaration* f_int = (*fs)[0];
    const Declaration* f_double = (*fs)[1];
    if (!f_int || !f_double) return 56;                    // 56: a null overload entry
    if (f_int->kind != DeclKind::Function
        || f_double->kind != DeclKind::Function) return 57;  // 57: an f is not a Function
    if (!f_int->ast_node || !f_double->ast_node) return 58;  // 58: an f has no AST node
    // Declaration order is parse order: f(int) was written first.
    if (!(f_int->ast_node->serial < f_double->ast_node->serial)) return 59;  // 59: bucket not in declaration order

    resolve_ambiguous(st, *root);
    mark_dependent_names(st, *root);
    InstanceRegistry registry;
    const bool progress = resolve_overloads(st, registry, d, *root);
    if (d.has_errors()) return 60;              // 60: the resolver reported an error
    if (!progress) return 61;                   // 61: hop 0 pinned nothing

    std::vector<const Node*> calls;
    collect_calls(*root, calls);
    if (calls.size() != 2) return 62;           // 62: not exactly 2 calls in the tree
    const Declaration* pin1 = pin_of(*calls[0]);
    const Declaration* pin2 = pin_of(*calls[1]);
    if (!pin1) return 63;                       // 63: f(1) unpinned
    if (!pin2) return 64;                       // 64: f(2.5) unpinned
    if (pin1 != f_int) return 65;               // 65: f(1) did not pick f(int)
    if (pin2 != f_double) return 66;            // 66: f(2.5) did not pick f(double)

    std::cout << "kids=" << root->children.size()
              << " decls=" << st.all_decls().size()
              << " calls=" << calls.size()
              << " progress=" << (progress ? 1 : 0)
              << " errs=" << (d.has_errors() ? 1 : 0) << "\n";
    return 42;
}
