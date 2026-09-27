// Execution-ladder probe — the parser on a TEMPLATE declaration.
// Split off the instantiate rung (2026-09-27): its probe trapped inside
// the parser under interpretation — `fresh(NodeKind::TemplateParamList,
// *tkw, *peek(p, gt_idx))` in rules/template_decl.cpp read a Node that
// was "not a struct value" — while the parser rung (no templates in its
// stream) passes. This probe isolates the parser + a template-parameter
// list, with the parser rung's TU set only (~2 min under cpplet).
// Expected exit: 42 (50,51,... name the failing assert).
// Merged with: the parser rung's TU set.
#include "diagnostics/diagnostics.h"
#include "lexer/token_lexer.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "preprocessor/preprocessed_token.h"
#include <iostream>
#include <string>
#include <vector>

// The source this probe hand-builds a token stream for (16 tokens):
//
//     template<class T> T id(T v) { return v; }

static std::size_t count_kind(const Node& n, NodeKind k) {
    std::size_t c = n.kind == k ? 1 : 0;
    for (const NodePtr& ch : n.children)
        if (ch) c += count_kind(*ch, k);
    return c;
}

int main() {
    std::string kw_template = "template", kw_class = "class", kw_return = "return";
    std::string id_T = "T", id_id = "id", id_v = "v";
    std::string p_lt = "<", p_gt = ">", p_lbrace = "{", p_rbrace = "}";
    std::string p_semi = ";", p_lparen = "(", p_rparen = ")";
    std::string path = "<probe>";

    std::vector<PreprocessedToken> in;
    PreprocessedToken t;
    const PreprocessedTokenKind ID = PreprocessedTokenKind::Identifier;
    const PreprocessedTokenKind PU = PreprocessedTokenKind::Punctuator;
    auto id = [&](const std::string& s) { t.kind = ID; t.lexeme = s; in.push_back(t); };
    auto pu = [&](const std::string& s) { t.kind = PU; t.lexeme = s; in.push_back(t); };
    // template < class T > T id ( T v ) { return v ; }
    id(kw_template); pu(p_lt); id(kw_class); id(id_T); pu(p_gt);
    id(id_T); id(id_id); pu(p_lparen); id(id_T); id(id_v); pu(p_rparen);
    pu(p_lbrace); id(kw_return); id(id_v); pu(p_semi); pu(p_rbrace);
    t.kind = PreprocessedTokenKind::EndOfFile; t.lexeme = std::string_view();
    in.push_back(t);

    Diagnostics d;
    TokenLexer lx(d, path);
    std::vector<Token> toks = lx.run(in);
    if (d.has_errors()) return 50;              // 50: phase 7 rejected the stream
    if (toks.size() < 16) return 51;            // 51: phase 7 lost tokens

    ParserOptions opts;
    opts.diagnostics = &d;
    NodePtr root = parse_tokens_spike(toks, opts);
    if (!root) return 52;                       // 52: the parser returned no tree
    if (d.has_errors()) return 53;              // 53: the parser reported an error
    if (root->children.size() != 1) return 54;  // 54: not exactly 1 top-level decl
    if (count_kind(*root, NodeKind::TemplateParamList) != 1) return 55;  // 55: no TemplateParamList
    if (count_kind(*root, NodeKind::TemplateTypeParam) != 1) return 56;  // 56: no TemplateTypeParam
    if (count_kind(*root, NodeKind::FuncDef) < 1) return 57;             // 57: no FuncDef

    std::cout << "kids=" << root->children.size()
              << " tpl=" << count_kind(*root, NodeKind::TemplateParamList)
              << " errs=" << (d.has_errors() ? 1 : 0) << "\n";
    return 42;
}
