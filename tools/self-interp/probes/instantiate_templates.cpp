// Execution-ladder probe — the instantiation segment.
// Entry points exercised, in run_pipeline's own order, on a real parse
// tree: TokenLexer::run() on hand-built PreprocessedTokens (phase 7) →
// parse_tokens_spike() → build_scopes() → resolve_ambiguous() →
// mark_dependent_names() → instantiate_all() → resolve_overloads(), so
// the template machinery runs in one program: deduction, the registry
// keys (canonical::spell), substitute, the instance bodies, and the
// resolver pinning calls to the INSTANCES.
// The lexeme strings are named locals so they OUTLIVE the string_views the
// PreprocessedTokens hold (as p7, scopes and resolve do).
// Expected exit: 42 (50,51,... name the failing assert).
// Merged with: the resolve rung's TU set (its link closure is a superset
//              of instantiate_all's).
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

// The source this probe hand-builds a token stream for (49 tokens):
//
//     template<class T> T id(T v) { return v; }
//     template<class T> struct Box { T v; T get() { return v; } };
//     int g() { Box<int> b; return id(1) + b.get(); }
//
// One function template deduced from a call, one class template named
// explicitly, and a member call on the instance: the registry must hold
// `id<int>` and `Box<int>`, and the two calls in g must pin to
// declarations that live in the INSTANCES, not in the primaries.

static void collect_calls(const Node& n, std::vector<const Node*>& out) {
    if (n.kind == NodeKind::CallExpr) out.push_back(&n);
    for (const NodePtr& c : n.children)
        if (c) collect_calls(*c, out);
}

static const Declaration* pin_of(const Node& call) {
    if (call.resolved_decl) return call.resolved_decl;
    if (!call.children.empty() && call.children[0])
        return call.children[0]->resolved_decl;
    return nullptr;
}

// True when `n` is `root` or sits below it.
static bool below(const Node& root, const Node* n) {
    if (&root == n) return true;
    for (const NodePtr& c : root.children)
        if (c && below(*c, n)) return true;
    return false;
}

int main() {
    // Named storage for every distinct lexeme — the tokens hold views.
    std::string kw_template = "template", kw_class = "class", kw_struct = "struct";
    std::string kw_int = "int", kw_return = "return";
    std::string id_T = "T", id_id = "id", id_v = "v", id_Box = "Box";
    std::string id_get = "get", id_g = "g", id_b = "b";
    std::string n_1 = "1";
    std::string p_lt = "<", p_gt = ">", p_lbrace = "{", p_rbrace = "}";
    std::string p_semi = ";", p_lparen = "(", p_rparen = ")";
    std::string p_plus = "+", p_dot = ".";
    std::string path = "<probe>";

    std::vector<PreprocessedToken> in;
    PreprocessedToken t;
    const PreprocessedTokenKind ID = PreprocessedTokenKind::Identifier;
    const PreprocessedTokenKind PU = PreprocessedTokenKind::Punctuator;
    const PreprocessedTokenKind NU = PreprocessedTokenKind::PreprocessingNumber;
    auto id = [&](const std::string& s) { t.kind = ID; t.lexeme = s; in.push_back(t); };
    auto pu = [&](const std::string& s) { t.kind = PU; t.lexeme = s; in.push_back(t); };
    auto nu = [&](const std::string& s) { t.kind = NU; t.lexeme = s; in.push_back(t); };
    // template < class T > T id ( T v ) { return v ; }
    id(kw_template); pu(p_lt); id(kw_class); id(id_T); pu(p_gt);
    id(id_T); id(id_id); pu(p_lparen); id(id_T); id(id_v); pu(p_rparen);
    pu(p_lbrace); id(kw_return); id(id_v); pu(p_semi); pu(p_rbrace);
    // template < class T > struct Box { T v ; T get ( ) { return v ; } } ;
    id(kw_template); pu(p_lt); id(kw_class); id(id_T); pu(p_gt);
    id(kw_struct); id(id_Box); pu(p_lbrace);
    id(id_T); id(id_v); pu(p_semi);
    id(id_T); id(id_get); pu(p_lparen); pu(p_rparen);
    pu(p_lbrace); id(kw_return); id(id_v); pu(p_semi); pu(p_rbrace);
    pu(p_rbrace); pu(p_semi);
    // int g ( ) { Box < int > b ; return id ( 1 ) + b . get ( ) ; }
    id(kw_int); id(id_g); pu(p_lparen); pu(p_rparen); pu(p_lbrace);
    id(id_Box); pu(p_lt); id(kw_int); pu(p_gt); id(id_b); pu(p_semi);
    id(kw_return); id(id_id); pu(p_lparen); nu(n_1); pu(p_rparen);
    pu(p_plus); id(id_b); pu(p_dot); id(id_get); pu(p_lparen); pu(p_rparen);
    pu(p_semi); pu(p_rbrace);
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
    const std::vector<Declaration*>* ids = g.find_direct("id");
    if (!ids || ids->empty() || !(*ids)[0]) return 54;     // 54: id unregistered
    const std::vector<Declaration*>* boxes = g.find_direct("Box");
    if (!boxes || boxes->empty() || !(*boxes)[0]) return 55;  // 55: Box unregistered
    const Node* id_primary = (*ids)[0]->ast_node;
    const Node* box_primary = (*boxes)[0]->ast_node;
    if (!id_primary || !box_primary) return 56;            // 56: a primary has no AST node

    resolve_ambiguous(st, *root);
    mark_dependent_names(st, *root);
    InstanceRegistry registry;
    instantiate_all(st, registry, d, *root, 64);
    if (d.has_errors()) return 57;              // 57: instantiation reported an error
    // A function template named in a CALL is instantiated on demand by
    // the resolver's deduction, not by instantiate_all's explicit walk.
    const bool progress = resolve_overloads(st, registry, d, *root);
    if (d.has_errors()) return 61;              // 61: the resolver reported an error
    if (!progress) return 62;                   // 62: hop 0 pinned nothing
    const Instance* id_inst = registry.find("id<int>");
    const Instance* box_inst = registry.find("Box<int>");
    if (!id_inst || !id_inst->tree || !box_inst || !box_inst->tree) {
        for (const auto& e : registry.entries())
            std::cout << "instance: " << e->name << "\n";
        if (!id_inst || !id_inst->tree) return 58;   // 58: no id<int> in the registry
        return 59;                                   // 59: no Box<int> in the registry
    }
    const Node* id_int = id_inst->tree.get();
    const Node* box_int = box_inst->tree.get();
    if (id_int == id_primary || box_int == box_primary) return 60;  // 60: an instance IS its primary

    // Only g's calls: the instance bodies hold none, the primaries hold none.
    std::vector<const Node*> calls;
    collect_calls(*root, calls);
    if (calls.size() != 2) return 63;           // 63: not exactly 2 calls in the tree
    const Declaration* p_id = pin_of(*calls[0]);
    const Declaration* p_get = pin_of(*calls[1]);
    if (!p_id) return 64;                       // 64: id(1) unpinned
    if (!p_get) return 65;                      // 65: b.get() unpinned
    if (!p_id->ast_node || !p_get->ast_node) return 66;    // 66: a pin has no AST node
    if (!below(*id_int, p_id->ast_node)) return 67;        // 67: id(1) not pinned INTO id<int>
    if (!below(*box_int, p_get->ast_node)) return 68;      // 68: b.get() not pinned INTO Box<int>

    std::cout << "kids=" << root->children.size()
              << " decls=" << st.all_decls().size()
              << " instances=" << registry.entries().size()
              << " calls=" << calls.size()
              << " errs=" << (d.has_errors() ? 1 : 0) << "\n";
    return 42;
}
