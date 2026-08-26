// Execution-ladder probe — the parser rung (rule-rewriting fixpoint).
// Entry point exercised: parse_tokens_spike() on hand-built tokens, so no
// lexer phase is involved.  The identifier token deliberately carries NO
// string_view payload: sx-parse.cpp's did, and tripped #926 in the PROBE's own
// line — a probe is a program subject to every bug the subject is.
// Expected exit: 42.  Currently traps (see docs/self-interp-recon.md §2).
// Merged with: src/parser/**.cpp, src/semantics/scope.cpp,
//              src/diagnostics/diagnostics.cpp, src/lexer/named_character_table*.cpp
#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/parser.h"
#include "parser/ast.h"
#include <iostream>
#include <vector>
int main() {
    std::vector<Token> toks;
    Token t;
    t.kind = TokenKind::Keyword;    t.payload = KeywordId::Int;         toks.push_back(t);
    t.kind = TokenKind::Keyword;    t.payload = KeywordId::Long;        toks.push_back(t);
    t.kind = TokenKind::Punctuator; t.payload = PunctuatorId::Semicolon; toks.push_back(t);
    t.kind = TokenKind::EndOfFile;  t.payload = std::monostate{};        toks.push_back(t);
    Diagnostics d;
    ParserOptions opts;
    opts.diagnostics = &d;
    NodePtr root = parse_tokens_spike(toks, opts);
    if (!root) return 50;
    std::cout << "kids=" << root->children.size() << " errs=" << (d.has_errors()?1:0) << "\n";
    if (root->children.empty()) return 51;
    std::cout << "kind0=" << (int)root->children[0]->kind << "\n";
    return 42;
}
