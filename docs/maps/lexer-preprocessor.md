# Lexer & preprocessor — module map (2026-07-06)

## Entry points & flow
- Driver `compiler.cpp` calls each phase's `run()` in sequence, once, inside the unified `run_pipeline(Stage)` (issues #289/#445; see docs/maps/driver-interp.md) — a pass change happens in one place for all modes.
- Phase 1 `SourceCharacterMapper::run` (source_character_mapper.cpp:6): bytes → normalized chars (CRLF/CR→LF, UCN decode).
- Phase 2 `LineSplicer::run` (line_splicer.cpp:58): deletes backslash-newline; skips raw-string content via its own `raw_string_length_at` (line_splicer.cpp:10-52).
- Phase 3 `PreprocessingTokenLexer::run` (preprocessing_token_lexer.cpp:552): dispatches `scan_identifier`/`scan_preprocessing_number`/`scan_string_or_character_literal` (raw-string branch 266-338)/`scan_header_name`/`try_scan_punctuator`; header-name recognition gated by `in_header_name_context_`/`expecting_directive_name_`, updated in `update_directive_state`.
- Phase 4 `Preprocessor::run` (preprocessor.cpp:1695): loop over the include stack (`active_stack_`); `#` at line start → `process_directive` (632); identifier → `expand_at_to_preprocessed` (1683) → `expand_at_to_pp` (1290-1681, ~390 lines: predefined macros/`_Pragma`/dispatch/arg pre-expansion/paste/rescan).
- Phase 5 `LiteralEscapeResolver::run` (literal_escape_resolver.cpp:129). Phase 6 `StringLiteralConcatenator::run` (string_literal_concatenator.cpp:156). Phase 7 `TokenLexer::run` (token_lexer.cpp:570): keyword table → alternative-token table → identifier (606).
- `#if`/`#elif`/`#embed limit(...)` all route through `ExpressionEvaluator`, rebuilt from a `Callbacks` struct at preprocessor.cpp:331 (directives) and again at 1010 (`#embed`).

## Key data structures
- `PreprocessingToken` (lexer/preprocessing_token.h:19): `lexeme` is a `string_view` into the phase-2 spliced buffer — buffer must outlive the token.
- `PreprocessedToken` (preprocessor/preprocessed_token.h:21): strict subset of pp-token kinds — no `Newline`/`HeaderName`/`#`/`##`.
- `Preprocessor::Source` (preprocessor.h:71): one included file; `spliced_source` is `unique_ptr<string>` so growing `all_sources_` (append-only, preprocessor.h:183-188) never dangles lexeme `string_view`s; `active_stack_` is the live include stack.
- `Preprocessor::MacroDefinition` (preprocessor.h:45): `param_uses_paste_or_stringify`/`va_args_uses_paste_or_stringify` flags suppress argument pre-expansion for params adjacent to `#`/`##`.
- Hide set `disabled`: plain `unordered_set<string_view>`, constructed fresh at each top-level call site (preprocessor.cpp:339, 568, 875, 896, 1019, 1688) then threaded by reference through recursive `expand_at_to_pp` — one set per expansion call, not per-token.
- `synthetic_lexeme_storage_` (preprocessor.h:201): `deque<string>` backing stringify/paste/`__LINE__`/`__FILE__` output so their lexeme `string_view`s stay valid.

## Invariants & landmines
- Both macro kinds run the `##` paste pass through `apply_pastes` (preprocessor.cpp:1256): the object-like path (1450-1470) pastes the body only when the definition-time `body_has_paste` flag is set, the function-like path always pastes after substitution (pass 2, 1712-1714). Object-like operands are pasted as written — there is no argument pre-expansion, so `#define A foo` / `#define B A ## bar` yields `Abar` (then rescanned), not `foobar`.
- Hide set is one `unordered_set` mutated across recursion (insert/erase at 1458/1717, checked at 1361), not a per-token hide set; argument pre-expansion instead uses an independent `fresh` set (1519, 1549). Consequence: rescanning doesn't consume across a replacement boundary — `#define g f` / `#define f(x) x`; `g(1)` leaves `f` unexpanded.
- `to_preprocessed` (preprocessor.cpp:145-174) silently maps stray `HeaderName`/`Newline` pp-tokens to `PreprocessedTokenKind::Invalid` (169-171), no diagnostic — these kinds should never reach phase 4 output.
- Raw-string delimiter detection is duplicated with different rules: `line_splicer.cpp:10-52` enforces the 16-char d-char-sequence cap and skips splicing only within that cap; `preprocessing_token_lexer.cpp:266-338` explicitly does not enforce the cap (comment at 275). A >16-char delimiter's content can get spliced (backslash-newline deleted) by phase 2 while phase 3 still accepts it as raw.
- `expression_evaluator.cpp` division/modulo by zero reports through `Callbacks::report_error` and then substitutes 0 for that operation (519 div, 534 mod), so evaluation continues and the conditional still gets a verdict — `#if 7/0 + 5` diagnoses AND takes the branch. A caller that leaves `report_error` unset gets the old silent-0 behaviour.
- Both arms of a `?:` in `#if` are still parsed and evaluated, but the untaken one runs inside `parse_arm` (expression_evaluator.cpp:12-24) with `unevaluated_depth_ > 0`, which makes `report_error` a no-op (8-11) — `#if 1 ? 1 : 1/0` is well-formed. The arm values themselves are both computed because the result's signedness is the common type of the two arms, so a new diagnostic added to a binary operator is suppressed correctly only if it goes through `report_error`.
- `parse_pp_number` (expression_evaluator.cpp:630-691) picks octal base from `lexeme[1] in '0'-'9'` (643-651, so `08`/`09` are octal-with-a-bad-digit rather than decimal); the digit loop (653-663) breaks on the first digit ≥ base, and whatever remains must satisfy `is_integer_suffix` (600-619) or it is reported through `report_error` (664-681) — `018`, `0b12`, `1.5` diagnose and keep the digits parsed so far. The `u`/`U` scan (684-687) still only decides signedness.
- `literal_escape_resolver.cpp` greedy `\x` hex escape (296-310) has no range check: `append_le(result, value, width)` (309) truncates the decoded value to `width` bytes with no diagnostic (`\xFFF` in a narrow-char string truncates silently).
- UTF-8/16/32 codec duplicated with different robustness: `literal_escape_resolver.cpp:17-114` rejects overlong UTF-8 and surrogate code points (e.g. 94); `string_literal_concatenator.cpp:31-136` `decode_one` performs no such rejection (e.g. 58-61 3-byte case).
- `preprocessor.h:32-33` doc comment marks `_Pragma` "out of scope"; it is fully implemented and dispatched inline from `expand_at_to_pp:1348-1384` via `apply_pragma_op`.
- `ExpressionEvaluator::Callbacks` (expression_evaluator.h:36, 6 fields) is reconstructed identically at preprocessor.cpp:342 and 1025 — a change to one callback (e.g. `has_embed`) must be mirrored in the other or `#embed limit()` and `#if`/`#elif` diverge.
- `process_if` gates on `currently_emitting()` (all frames), `#elif`/`#elifdef` on `outer_emitting()` (all but the topmost, which is the frame they're deciding). Using `outer_emitting()` for `#if` would evaluate the expression of a `#if` nested inside a skipped group and diagnose dead code.

## Debug recipe
- `--dump-pp-tokens` (compiler.cpp:171, via `tokenize_through_phase_3` at 54) = phase-3 output. Wrong here (before any macro logic) means the raw lexer misclassified something: check `Invalid` kind, missing `HeaderName` inside `#include`, wrong `at_line_start`/`has_leading_space`.
- `--dump-preprocessed-tokens` (compiler.cpp:197) = phase-4 output (`Preprocessor::run`). Wrong with correct phase-3 output points at directive handling or `expand_at_to_pp`: look for un-pasted `##`/`#`, unexpanded identifiers (hide-set/rescan bug), wrong conditional-branch inclusion.
- `--dump-escape-resolved-tokens` (compiler.cpp:236) = phase-5 output. Wrong with correct phase-4 output means an escape (`\x`, `\N{}`, UCN) decoded wrong — diff raw lexeme vs. decoded bytes.
- `--dump-concatenated-tokens` (compiler.cpp:259) = phase-6 output. Wrong here means adjacent string literals failed to merge, or merged with the wrong encoding-prefix/element width.
- `--dump-tokens` (compiler.cpp:519) = phase-7 output, final `Token` stream. Wrong with correct phase-6 output means keyword/punctuator table lookup or pp-number literal parsing is wrong (token_lexer.cpp:570, keyword_table at 352).
- `<input>.trace` parser step-trace is opt-in via `CPPLET_TRACE=1` (no env var → no file). `CPPLET_DBG_CHAIN`/`CPPLET_PARSER_STATS` are parser-side, irrelevant here.

## Hotspots
- `Preprocessor::expand_at_to_pp` (preprocessor.cpp:1346-1725) — predefined-macro special cases, `_Pragma`, object/function-like dispatch, arg pre-expansion with per-arg fresh hide set, `__VA_ARGS__`/`__VA_OPT__` assembly, stringify, paste, rescan, all in one ~380-line function.
- `Preprocessor::parse_invocation_arguments` (preprocessor.cpp:1285) — must track nested `(`/`)` depth and comma-splitting; its `raw_args` output feeds both paste-adjacency checks and pre-expansion.
- `Preprocessor::paste` (1220) + `Preprocessor::apply_pastes` (1256, called from both macro paths) — left-associative `##` chaining, re-derives the pasted token's kind from its first character.
- `Preprocessor::process_embed` (declared preprocessor.h:120, doc 111-119) — `limit()`/`prefix()`/`suffix()`/`if_empty()` each macro-expand their argument, and `limit()` additionally runs a full `ExpressionEvaluator`.
- `ExpressionEvaluator::parse_pp_number` (expression_evaluator.cpp:630-691) — base detection, digit loop, suffix validation, and the signedness scan interact non-obviously (see landmines).
- `PreprocessingTokenLexer::scan_string_or_character_literal` raw-string branch (266-338) — delimiter scan with unenforced 16-char cap, ud-suffix reuse of a locally duplicated `consume_one_id_char` lambda (also at 373).
- `line_splicer.cpp::raw_string_length_at` (10-52) — must stay byte-for-byte in sync with the phase-3 raw-string scan or corrupt content silently under line splicing.
- `Preprocessor::to_preprocessed` (145-174) — sole pp-token→preprocessed-token kind narrowing point; silently drops `HeaderName`/`Newline` to `Invalid`.
