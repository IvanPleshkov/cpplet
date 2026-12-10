// Execution-ladder probe — the execution segment (Tree IR → the CPS
// interpreter running the program). The LAST pipeline segment: the lower
// rung's pipeline (tools/self-interp/probes/lower_tree_ir.cpp) taken one
// step further, through what Compiler::run_pipeline (src/compiler.cpp,
// the "LOWER" and "RUN (--execute)" blocks) does after lower_to_ir:
//
//     ir::CpsInterpBackend backend;
//     backend.set_symbol_table(&st);
//     DefaultRuntimeHost runtime_host;
//     backend.set_runtime_host(&runtime_host);
//     backend.compile_module(*module);
//     ... evaluate_static_asserts ...
//     backend.evaluate(*module->entry, {})     // `int main()`: arity 0
//
// then asserts the guest program's RESULT and the #901 / #906 liveness
// record (the interpreter really entered main and took transitions).
//
// Passes, in run_pipeline's order — the MINIMAL subsequence this
// template-free, lambda-free, std-free source needs (the lower probe's
// list, which this source shares: see its header for the per-pass
// reasons). New shapes here versus the lower probe, and why they need no
// extra pass: the `for` is a plain for-statement (desugar_range_for_loops
// / rewrite_array_range_fors only touch range-for); `++i` / `s += f(i)`
// on `int` are builtin operators (no operator overload to resolve);
// `main` is found by lower_to_ir itself (Module::entry).
//   - CALLED: TokenLexer::run, parse_tokens_spike, build_scopes,
//     resolve_ambiguous, mark_dependent_names, instantiate_all,
//     resolve_overloads (once — the fixpoint's second hop reports no
//     progress), lower_to_ir, then the RUN block below.
//   - skipped after lower_to_ir: the driver-side Module stamps
//     (contracts_semantic — no contract; source_file_path / tu_paths —
//     diagnostics text only); the second wave
//     (fold_template_arg_constants_with_backend /
//     fold_instance_template_args_with_backend / enforce_consteval_calls
//     — no template argument, no consteval: they would fold nothing and
//     the re-lower block would not run); the CPPLET_UNTYPED_STRICT
//     sites (knob unset); drop_unreferenced_instance_bodies (no
//     instance); the arity check (main() has 0 parameters, so
//     `evaluate(entry, {})` is the driver's route, not evaluate_main).
//   - evaluate_static_asserts: CALLED (no static_assert — a no-op walk,
//     but it is the one compile-time use of the backend the RUN block
//     makes before the program starts).
// The lexeme strings are named locals so they OUTLIVE the string_views the
// PreprocessedTokens hold (as p7, scopes, resolve, instantiate and lower
// do).
// Expected exit: 42 (50,51,... name the failing assert).
// Merged with: the lower rung's TU set + src/backends/cps_interp/
//              cps_interp.cpp + guest_memory.cpp (#2300 T7a) +
//              src/backends/address_space.cpp + src/backends/interp_ops.cpp +
//              src/runtime/default_runtime_host.cpp (the HOST link of
//              this probe against exactly that set resolves every
//              symbol — `HOST=1 tools/self-interp-rung.sh execute`).
#include "backends/cps_interp/cps_interp.h"
#include "diagnostics/diagnostics.h"
#include "execution_liveness.h"
#include "ir/constexpr_eval.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "lexer/token_lexer.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "preprocessor/preprocessed_token.h"
#include "runtime/default_runtime_host.h"
#include "semantics/declaration.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"
#include "semantics/resolver.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"
#include "target/target.h"
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <variant>
#include <vector>

// The source this probe hand-builds a token stream for (46 tokens):
//
//     int f(int p) { return p + 1; }
//     int main() { int s = 0; for (int i = 0; i < 3; ++i) s += f(i);
//                  return s + 36; }
//
// A call, a loop and a local: s = f(0) + f(1) + f(2) = 1 + 2 + 3 = 6,
// so the guest returns 6 + 36 = 42.

static int count_kind(const ir::IrNode& n, ir::IrKind k) {
    int c = n.kind == k ? 1 : 0;
    for (const ir::IrNodePtr& ch : n.children)
        if (ch) c += count_kind(*ch, k);
    return c;
}

int main() {
    // Named storage for every distinct lexeme — the tokens hold views.
    std::string kw_int = "int", kw_return = "return", kw_for = "for";
    std::string id_f = "f", id_p = "p", id_main = "main", id_s = "s", id_i = "i";
    std::string n_0 = "0", n_1 = "1", n_3 = "3", n_36 = "36";
    std::string p_lbrace = "{", p_rbrace = "}", p_semi = ";";
    std::string p_lparen = "(", p_rparen = ")";
    std::string p_plus = "+", p_eq = "=", p_lt = "<", p_inc = "++", p_pluseq = "+=";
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
    // int main ( ) { int s = 0 ;
    id(kw_int); id(id_main); pu(p_lparen); pu(p_rparen); pu(p_lbrace);
    id(kw_int); id(id_s); pu(p_eq); nu(n_0); pu(p_semi);
    // for ( int i = 0 ; i < 3 ; ++ i ) s += f ( i ) ;
    id(kw_for); pu(p_lparen); id(kw_int); id(id_i); pu(p_eq); nu(n_0);
    pu(p_semi); id(id_i); pu(p_lt); nu(n_3); pu(p_semi); pu(p_inc); id(id_i);
    pu(p_rparen); id(id_s); pu(p_pluseq); id(id_f); pu(p_lparen); id(id_i);
    pu(p_rparen); pu(p_semi);
    // return s + 36 ; }
    id(kw_return); id(id_s); pu(p_plus); nu(n_36); pu(p_semi); pu(p_rbrace);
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
    resolve_ambiguous(st, *root);
    mark_dependent_names(st, *root);
    InstanceRegistry registry;
    instantiate_all(st, registry, d, *root, 64);
    if (d.has_errors()) return 54;              // 54: instantiation reported an error
    resolve_overloads(st, registry, d, *root);
    if (d.has_errors()) return 55;              // 55: the resolver reported an error

    std::unique_ptr<ir::Module> m =
        ir::lower_to_ir(*root, st, d, registry, target::default_target());
    if (!m) return 56;                          // 56: lower_to_ir returned no Module
    if (d.has_errors()) return 57;              // 57: lowering reported an error
    if (!m->entry) return 58;                   // 58: no entry point (main) found
    if (!m->entry->body) return 59;             // 59: main has no body
    if (!m->entry->params.empty()) return 60;   // 60: main() has parameters
    int placeholders = 0;
    for (const auto& fn : m->functions)
        if (fn && fn->body) placeholders += count_kind(*fn->body, ir::IrKind::Placeholder);
    if (placeholders != 0) return 61;           // 61: a Placeholder in a body

    // ---- the RUN block of Compiler::run_pipeline ----
    ir::CpsInterpBackend backend;
    backend.set_symbol_table(&st);
    DefaultRuntimeHost runtime_host;
    backend.set_runtime_host(&runtime_host);
    backend.compile_module(*m);
    ir::evaluate_static_asserts(*m, backend, d);
    if (d.has_errors()) return 62;              // 62: a static_assert "failed"

    ir::Value result;
    try {
        result = backend.evaluate(*m->entry, {});
    } catch (const std::exception& e) {
        std::cout << "guest trapped: " << e.what() << "\n";
        return 63;                              // 63: the guest program trapped
    }
    // #2300 T5 — an integer register value is an `ir::Wide`. Since T7e
    // stage 3 `Value::payload` is an `ir::Payload`, not a `std::variant`:
    // its accessor is `ir::get_if` (#1951 — `std::get_if` stopped
    // compiling on the host; cpplet's own over-permissive `std::get_if`
    // kept accepting it).
    const ir::Wide* rv = ir::get_if<ir::Wide>(&result.payload);
    if (!rv) return 64;                         // 64: main's value is not an int
    const ExecutionLiveness& live = backend.liveness();
    if (!live.entered_main) return 65;          // 65: the interpreter never entered main
    if (live.transitions == 0) return 66;       // 66: the interpreter took no step
    if (live.completion != ExecutionLiveness::Completion::Returned)
        return 67;                              // 67: the run did not complete by return
    if (d.has_errors()) return 68;              // 68: the run left a diagnostic
    if (*rv != ir::Wide::from_i64(42)) return 69;   // 69: the guest returned the wrong value

    std::cout << "kids=" << root->children.size()
              << " functions=" << m->functions.size()
              << " result=" << rv->low_i64()
              << " steps=" << (live.transitions > 0 ? "nonzero" : "zero")
              << " errs=" << (d.has_errors() ? 1 : 0) << "\n";
    return 42;
}
