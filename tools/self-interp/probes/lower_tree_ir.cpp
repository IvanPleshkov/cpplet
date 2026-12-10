// Execution-ladder probe — the lowering segment (AST → Tree IR).
// Entry points exercised, in run_pipeline's own order, on a real parse
// tree: TokenLexer::run() on hand-built PreprocessedTokens (phase 7) →
// parse_tokens_spike() → build_scopes() → resolve_ambiguous() →
// mark_dependent_names() → instantiate_all() → resolve_overloads() →
// ir::lower_to_ir(), then walks the Module it returns, so the whole
// Lowerer (collect, bodies, stmt / expr / call / type lowering, the
// by-value funnel) runs in one program.
//
// The pass sequence is the MINIMAL subsequence of Compiler::run_pipeline
// (src/compiler.cpp) that this template-free, lambda-free, std-free source
// needs; every other pass is a no-op on it:
//   - stamp_tu_order: not called — a single TU keeps tu_index 0 (the
//     default), which is what stamp_tu_order would write.
//   - parser_rescue / merge_out_of_line_template_members /
//     unconstrain_declared_placeholders / lower_lambdas /
//     derive_comparison_ops / abbreviate_function_templates /
//     merge_out_of_line_template_members#abbreviated /
//     fold_noexcept_operator / desugar_range_for_loops / expand_template_for
//     / synth_coroutine_frames: no rescue shape, no out-of-line member, no
//     constrained placeholder, no lambda, no defaulted <=>, no `auto` parameter, no noexcept(expr), no
//     range-for, no template for, no coroutine.
//   - build_scopes: CALLED (every later pass reads the SymbolTable).
//   - rewrite_array_range_fors / bind_capture_types /
//     expand_structured_binding_packs / desugar_tuple_like_bindings: no
//     range-for, no capture, no structured binding.
//   - the thirteen validate_* passes: diagnostics only; the source is
//     valid, and a rejection would stop the pipeline at GATE 1 anyway.
//   - resolve_ambiguous / mark_dependent_names: CALLED (as the
//     instantiate rung does; the resolver reads the marks).
//   - fold_reflection_operator / fold_splicer / complete_aggregates /
//     fold_intrinsics / reduce_member_alias_args / fold_variable_templates
//     / apply_ctad / fold_template_arg_constants
//     / evaluate_if_constexpr: no reflection, no aggregate, no intrinsic,
//     no alias, no variable template, no constraint, no CTAD, no NTTP, no
//     if constexpr.
//   - instantiate_all: CALLED (the INST segment's spine; it builds nothing
//     here — kept so the registry is in the state lower_to_ir expects).
//   - resolve_auto_types / resolve_capture_auto_types: no `auto`.
//   - resolve_overloads: CALLED once (hop 0 pins f(1)); the fixpoint's
//     second hop would report no progress.
//   - report_unviable_calls / report_unsatisfied_placeholders / the CORO segment / the member-alias cycle
//     drain: diagnostics only / no coroutine.
//   - mark_dependent_names#final / fold_intrinsics#final /
//     evaluate_if_constexpr#final / mark_superseded_pattern_closures:
//     nothing dependent, no intrinsic, no closure.
//   - lower_to_ir: CALLED — the segment under test.
// The lexeme strings are named locals so they OUTLIVE the string_views the
// PreprocessedTokens hold (as p7, scopes, resolve and instantiate do).
// Expected exit: 42 (50,51,... name the failing assert).
// Merged with: the instantiate rung's TU set + src/ir/*.cpp (the lowerer
//              and everything it reaches; the HOST link of this probe
//              against exactly that set resolves every symbol).
#include "diagnostics/diagnostics.h"
#include "ir/ir.h"
#include "ir/lower.h"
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
#include "target/target.h"
#include <iostream>
#include <memory>
#include <string>
#include <vector>

// The source this probe hand-builds a token stream for (32 tokens):
//
//     int f(int p) { return p + 1; }
//     int g() { int x = f(1); return x * 2; }
//
// Two plain functions and one call: the Module must hold f and g with
// bodies, g's body must hold a Call whose callee IS f, and nothing may
// lower to a Placeholder.

static int count_kind(const ir::IrNode& n, ir::IrKind k) {
    int c = n.kind == k ? 1 : 0;
    for (const ir::IrNodePtr& ch : n.children)
        if (ch) c += count_kind(*ch, k);
    return c;
}

static bool calls_to(const ir::IrNode& n, const ir::Function* callee) {
    if (n.kind == ir::IrKind::Call && n.callee == callee) return true;
    for (const ir::IrNodePtr& ch : n.children)
        if (ch && calls_to(*ch, callee)) return true;
    return false;
}

int main() {
    // Named storage for every distinct lexeme — the tokens hold views.
    std::string kw_int = "int", kw_return = "return";
    std::string id_f = "f", id_p = "p", id_g = "g", id_x = "x";
    std::string n_1 = "1", n_2 = "2";
    std::string p_lbrace = "{", p_rbrace = "}", p_semi = ";";
    std::string p_lparen = "(", p_rparen = ")";
    std::string p_plus = "+", p_star = "*", p_eq = "=";
    std::string path = "<probe>";

    std::vector<PreprocessedToken> in;
    PreprocessedToken t;
    const PreprocessedTokenKind ID = PreprocessedTokenKind::Identifier;
    const PreprocessedTokenKind PU = PreprocessedTokenKind::Punctuator;
    const PreprocessedTokenKind NU = PreprocessedTokenKind::PreprocessingNumber;
    auto id = [&](const std::string& s) { t.kind = ID; t.lexeme = s; in.push_back(t); };
    auto pu = [&](const std::string& s) { t.kind = PU; t.lexeme = s; in.push_back(t); };
    auto nu = [&](const std::string& s) { t.kind = NU; t.lexeme = s; in.push_back(t); };
    // int f ( int p ) { return p + 1 ; }
    id(kw_int); id(id_f); pu(p_lparen); id(kw_int); id(id_p); pu(p_rparen);
    pu(p_lbrace); id(kw_return); id(id_p); pu(p_plus); nu(n_1); pu(p_semi);
    pu(p_rbrace);
    // int g ( ) { int x = f ( 1 ) ; return x * 2 ; }
    id(kw_int); id(id_g); pu(p_lparen); pu(p_rparen); pu(p_lbrace);
    id(kw_int); id(id_x); pu(p_eq); id(id_f); pu(p_lparen); nu(n_1);
    pu(p_rparen); pu(p_semi);
    id(kw_return); id(id_x); pu(p_star); nu(n_2); pu(p_semi); pu(p_rbrace);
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
    if (root->children.size() < 2) return 53;   // 53: fewer than 2 top-level decls

    SymbolTable st(target::default_target());
    build_scopes(st, *root);
    const Scope& gsc = st.root();
    const std::vector<Declaration*>* fs = gsc.find_direct("f");
    if (!fs || fs->empty() || !(*fs)[0]) return 54;   // 54: f unregistered
    const std::vector<Declaration*>* gs = gsc.find_direct("g");
    if (!gs || gs->empty() || !(*gs)[0]) return 55;   // 55: g unregistered

    resolve_ambiguous(st, *root);
    mark_dependent_names(st, *root);
    InstanceRegistry registry;
    instantiate_all(st, registry, d, *root, 64);
    if (d.has_errors()) return 56;              // 56: instantiation reported an error
    resolve_overloads(st, registry, d, *root);
    if (d.has_errors()) return 57;              // 57: the resolver reported an error

    std::unique_ptr<ir::Module> m =
        ir::lower_to_ir(*root, st, d, registry, target::default_target());
    if (!m) return 58;                          // 58: lower_to_ir returned no Module
    if (d.has_errors()) return 59;              // 59: lowering reported an error

    const ir::Function* f = nullptr;
    const ir::Function* g = nullptr;
    int placeholders = 0;
    for (const auto& fn : m->functions) {
        if (!fn) continue;
        if (fn->name == "f") f = fn.get();
        if (fn->name == "g") g = fn.get();
        if (fn->body) placeholders += count_kind(*fn->body, ir::IrKind::Placeholder);
    }
    if (!f) return 60;                          // 60: no Function f
    if (!g) return 61;                          // 61: no Function g
    if (!f->body) return 62;                    // 62: f has no body
    if (!g->body) return 63;                    // 63: g has no body
    if (placeholders != 0) return 64;           // 64: a Placeholder in a body
    if (count_kind(*g->body, ir::IrKind::Call) != 1) return 65;  // 65: g holds != 1 Call
    if (!calls_to(*g->body, f)) return 66;      // 66: g's Call does not target f
    if (count_kind(*f->body, ir::IrKind::Call) != 0) return 67;  // 67: f holds a Call

    // The IR DUMP (ir::dump_module) is NOT asserted on here: it takes a
    // `std::ostream&`, which in cpplet's std/ is `basic_ostream<char>` —
    // a different type from `std::cout`'s `__ostream` (std/iostream's
    // header comment), and std::ostringstream's `str()` is a `throw 0;`
    // stub (std/sstream). The two walks above assert the same facts
    // on the Module itself: no Placeholder node, and g's Call targets f.
    std::cout << "kids=" << root->children.size()
              << " functions=" << m->functions.size()
              << " g_calls=" << count_kind(*g->body, ir::IrKind::Call)
              << " errs=" << (d.has_errors() ? 1 : 0) << "\n";
    return 42;
}
