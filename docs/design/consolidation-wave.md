# Consolidation wave — one speller, one ownership funnel, loud untyped

Milestone: https://github.com/IvanPleshkov/cpplet/milestone/1 (opened
2026-08-28). Research reports (read-only inventories with file:line evidence,
one per family): [spellers](consolidation/spellers.md) ·
[ownership](consolidation/ownership.md) · [untyped](consolidation/untyped.md)
· [duplicated predicates](consolidation/dups.md). Per-step landing evidence
(what moved, what was byte-identical, what the reviewers caught) is archived
in [consolidation/landing-log.md](consolidation/landing-log.md) — history,
not status. **This file is the status page: §0 is the session start.**

## 0. Session start — status as of 2026-09-10 evening (HEAD c7091e4c; the 09-09/10 night + the 09-10 day run below, then the 09-09 night, the 09-08 day run, then the 09-07/08 night, the 09-07 night, the 09-06 wave, the day run and night 3; the table in §3) — was: (HEAD 65bced2d; the 09-07/08 night below, then the 09-07 night, the 09-06 wave, the day run and night 3; the table in §3) — was: (HEAD 7c66733a; the 8-h night below, then the 09-06 wave, the day run and night 3; the table in §3) — was: (HEAD 5c6106a8; the 6-h wave below, then the day run and night 3; the table in §3) — was: (HEAD cbc2435d; night 3 and the day run below, the table in §3)

**Night 2026-09-09 23:11 (crashed ~00:15 with ten agents at load 45) → resumed 09-10 10:55 for 2 h (eaten by the Mac's sleep) → the 5-h day run 12:45 → 16:55 (owner: «запускаем обычный ночной прогон, отдавая в opus все что можно», then «продолжаем сейчас, лимит 2 часа», then «запускаем прогон на 5 часов, сервер доступен»).** The first ordinary run after the consolidation: seven fixes, every one through Opus fix + Opus adversarial review, most through two or three rounds, landed as ONE chain — #1391 7afd03a0, #1392 85c61209, #1397 a2c2ba55, #1380 (the value-category half) 85b0913c, #1390 2dd41f19, #1398 (A) ccb7b1af, #1394 0c2328db, plus one golden re-bless c7091e4c (#1392's re-blessed golden met #1398's new ` deleted` token — the only unit failure of job 960, code identical). What the rounds taught: #1394's round 1 was a 491-line one-sided validator (rejected as a crutch without review — the root was overload.cpp's pin site keeping the ordinary-lookup pin when every candidate was refused; rounds 2–3 = a viability RECORD drained after the fixpoint's final round, TU-root-only); #1398's rounds showed that a ladder bucket must read a FACT (a `deleted` token in the dump), not an absence, and its parse fix made the per-function judge STRICTER than every earlier night believed (8051 functions had been keyed as 3292); #1392's by-value `operator=(B o)` (copy-and-swap) and #1397's `twice(21)` read as a functional cast were the kind of standard-text detail the reviews exist for. Gates: job 950 (the first five) unit 2339/0/4, FULL std 895/0/2, sweep 198/198 (sixteen load TIMEOUTs re-run alone by the gate, every one dumped), parser 42 (1072 s under the owner's LLM job), scopes 42, ladder **304 → 291 = 291 + 0** judged by function against night3c — 0 pre-existing non-lambda functions gaining, closures 83 → 70 with no reason higher (the −13 = #1397's seven `deleting_subobject` enumerators and the rest of the five); job 960 (the seven) unit 2361/1/4 (the golden above), FULL std 895/0/2, sweep 198/198, parser 42, scopes 42, ladder **292 = 179 concrete + 113 dead** judged by function against job 950's 291 — 0 pre-existing non-lambda functions gaining, closures 70 → 71 with the +1 = #1394's own `provably_different_canonical_type` lambda at the pre-existing `qualified-name expression: unsupported decl kind` gap (own code, the same gap #1385's `same_canonical_type` sits at); the whole-program count now separates REACHABLE debt (179) from the never-called copy members of move-only instances (113, #1398's bucket — clang never instantiates them), so the ladder's headline from here on is `concrete`. Filed #1399–#1411. Environment lessons: cap a run at six agents; `caffeinate -dims` for every run.

**Night 2026-09-08 21:47 → 09-09 07:47 (10 h, owner: «тогда стартуем… лимит по времени — 10 часов»; the server mine from ~00:47, its disk at 99 % but usable) — "finish the consolidation": the residue the interim assessment listed (C2 via #1283, C6, the C5 parked arms, the C4 residue #992/#991, the A9 remainder, C-5b, the #1228 slow path, #1313, the B assignment leg) worked as ordinary reviewed fixes, up to eight Opus agents in worktrees at once, and the landings as TWO batches.** Batch 1 = job 900 on main: TEN fixes landed at bce84095 — #1313 79a5cc7f (an ENVIRONMENT callback for the alias-template argument reduction), C-5b (a) 4d7c248d (#1204 #1212 #1213), the C4 residue #992 33e3467d / #991 797d70b8, C2 gap 3 = #1058+#1315 3594d894 and #1296 aa048f52 (closure field / parameter / return types from the entity in the instance), the #1228 slow path ffe84749 (the `<expr>` fallback DELETED), A9e 303581f0 (three more Contract data retired, `TruncatedLeaf` STOPPED, `FillGap` CLOSED — A9 is done as far as the registry's shape allows), C2 gap 2 7530c0f3 (#1283's ADL probe), and #1339 bce84095 — the third hole of the B ASSIGNMENT LEG (ownership.md step 9, written tonight: the #960 `pick_same_class_assign` route deleted); unit 2286/0/4, FULL std 890/0/2, sweep 198/198, parser 42, scopes 42, ladder **324 → 254 = 254 + 0**, 0 pre-existing non-lambda functions gaining (closures +3 = #1313's own environment lambdas at the capture gap). Batch 2 = a LANDING CHAIN of reviewed commits above main (`.claude/worktrees/chain`: one commit per accepted patch with its final message; job patches cut as the chain's diff; landing = a fast-forward merge): #1337+#1338 (implicitly-deleted special members — the B leg's holes 1–2; std/utility `pair` `= default`), #1147 (closure special members per [expr.prim.lambda.closure]/13), #1350 / #1346 / #1347 (the speller: `&`/`&&` collapse on a peeled child, `Pos::ArgHead`, the key HEAD namespace-qualified + `$tuN::`), C-5b (b) (`Contract::reduce` RETIRED), #1341, #1375 (ONE `fill_default_arg`), #1368 (std/vector relocation by construction; its operator report PARKED behind #1380), #1367 (a function-local class and a namespace class of one name are two classes everywhere), #1381, #1385 and #1370+#1384 — and the chain's OWN regressions were caught by the instruments the wave built: job 910's `scopes` rung TRAPPED on #1337's deleted-copy detection exposing a wrong converting-constructor pick (`return m;` into `optional<Match>` probed as an LVALUE — #1381, the night's blocker, fixed in 48 min), and the #1370 review found #1384 (a deleted copy beside a discarded TRIVIAL move refused valid programs main runs) and then the MIRROR ([class.copy.ctor]/10: a defaulted move defined as deleted is IGNORED by overload resolution — implemented at the synthesis, round 3, and on the operator route, round 3b). The chain's ladder (job 920, chain 24): **254 → 305 = 305 + 0**, 24 pre-existing non-lambda functions GAINING — every one the same loud reason, `no callable copy constructor`, in copy members of MOVE-ONLY instances the program never calls (`optional<X_logic::Match>` ×14, `vector<move-only T>` ×7, `allocator_traits::construct` ×2, `__umap_node` ×2): #1337's DESIGNED silent → loud conversion at the pre-existing gap #1398 (cpplet instantiates every member eagerly where [temp.inst]/3 instantiates only what is used — clang never instantiates those bodies), plus closures +7 = #1337's own `deleting_subobject` lambda at the local-enumerator gap #1397; both rungs pass, so none of it executes. The chain LANDED at 05:48 as a fast-forward of main to **7f247f20** after job 940 (unit 2321/0/4, FULL std 894/0/2, sweep 198/198, parser 42, scopes 42; ladder **305 → 304 = 304 + 0**, judged by function against chain 24: ONE function gaining — `same_canonical_type` itself, #1385's own new code at the pre-existing `qualified-name expression: unsupported decl kind` gap — closures equal by reason multiset); 26 commits above 34ceca71 tonight, hub pushed, NOT pushed to GitHub (the owner pushes); issues closed with their landing hashes. C2 (b)(c)(d) were MEASURED and PARKED (a fourth gap family, `tuple_element<…>::type&` parameters in an instance, traps the parser rung — on #1283). Filed #1337–#1398. Method lessons in the night log (run/local/cw/night-0909-log.md): `cd $W || exit 1` before any destructive git command (the 23:15 incident ran `reset --hard; clean` in MAIN), a chain of stacked fixes needs the rung on every gate, a `pkill -f` pattern that appears in your own ssh line kills the session (three times tonight — bracket the pattern or kill by pid), `timeout` does not exist on macOS.

**Night 3 (2026-09-05 23:12 → 09-06 ~08:00, 10 h, three Opus slots + the
server queue) — the dependent-declarations family is at its floor.**
Four landings, each reviewed adversarially, gated on the server (unit /
FULL std / sweep / both rungs) and laddered against ONE base with the
per-function judge: **#1192** f3379b91 (three phase-1 pins — closure
type, enum type, a class name hidden by its base's inherited CONSTRUCTORS
— and C-4 rule (a) ARMED: an unresolved NameRef in a key is a refusal;
round 2 after the ladder's per-function judge caught what unit + full
std + sweep + an ACCEPT review had all missed: a parameter NAME inside a
function-type argument read as an unresolved use, `std::function<void(
string_view message)>` members losing `operator()` whole-program —
ladder 760 = 724 + 36 vs 822 = 786 + 36), **#1201** f2ca3ff6 (SCOPE 2 of
the #854 gate DELETED — the owner decision resolved by MEASUREMENT: cb130
no longer needed the hatch, cost 0 — the refusal moved UP to the six
request roots behind ONE predicate, `materialize_one`'s dependent-key
arm is an ARMED internal invariant, the #1179 stamp retired; ladder
**720 = 720 + 0**, `dependent` reads 0 by construction from here on),
**#1191** 4f62178c (deduction guides in declarator form parse — four
stacked parser defects incl. a `consumed` raw-vs-alive hang; ladder
neutral), **C-5a** 4e1df37e (the ONE engine peels an instance's member
alias through one environment callback; one of C-5's three STOPPED
retirements lands byte-clean; five rounds: a dead second callback, a
silent depth bound, a per-node guard that let cyclic aliases HANG, a
text key that collided across namespaces — the guard now keys on the
primary DECLARATION + arguments + member; ladder +5 = own code at
pre-existing gaps). Final ladder at 4e1df37e: **725 = 725 concrete + 0 dependent / 68 507 functions / 453 with Placeholders** (the per-function judge vs the #1192 ladder: the only two non-lambda gains are C-5a's own — the guard ctor's `stderr` trace and the `deque<unique_ptr<Node>>` initialiser #1214; closures 237 → 238, own lambdas; every pre-existing function at or below its count). `[key-stat]`
keys.in 368/367 → **288/288**. Filed #1201–#1214. The `scopes` rung is
unchanged at #1140 — it is the queue now.

**Day 09-08 13:02 → 21:02 (8 h, server UP — disk 100 % full with the owner's other data, root writing into the ext4 reserve; three to five Opus slots + reviewers; COMBINED server jobs judged by function).** Landed, every one reviewed (Opus, adversarial, shape-targeted probes; 3 of 11 fixes needed a round 2 from a REJECT — #1300 (a third registration-order walker, `build_vtables`, silently lost a middle-class virtual override), #1251 (a nested brace element under an NSDMI lost phase 1 through `select_il_ctor`'s storage gate), #1245 (a member-template conversion operator refused at a base slot)), server-gated (unit + FULL std + sweep + `parser` + `scopes`) and laddered as COMBINED jobs with the per-function judge: comboG = **#1306 + #1307** 47ae4195 (Fable: the two speller DRIFTs were ONE contract gap — `peel_under` gated on `Pos`, cb105's literal rule is a PATH rule and an ARG position peels under every contract; the engine's `DecltypeExpr` arm spells `decltype(<lambda>)` from the closure name; two behavioural pins the review found — `h.template as<value_type>()` and `BL::sget()` through an alias of the instance), **#1311** 5fa99056 (`std::function<std::string()>` parsed as a CALL in a type slot — the resolver applies [temp.arg]/3 type-id-wins on a niladic call whose head is a type; the issue's local-class theory did not reproduce; lands the effect #1228 held back, the C5 hole being #1245), **#1303 + #1164** 3273880a (`alias_target_type` had no `decltype(nullptr)` terminator — `nullptr_t` overloads were never viable, `p == nullptr` on a unique_ptr was a built-in compare over `operator bool`), **#1302** 89bb950b (the member-template INSTANCE arms and the `DeclModifierList` free-function arm walk their bodies through #1292's ONE helper); ladder **342 → 336 = 336 + 0**, 0 non-lambda functions gaining, closures none higher; comboH = **#1300** 79c8265a (round 2: THREE registration-order walkers — `flatten_class_fields`, `flatten_class_methods`, `build_vtables` — on ONE `bases_first_order`; `dynamic_method_lookup` ties by owner ancestry; round 1 lost a middle-class virtual override), **#1259** ba612358 (the injected-class-name in TYPE positions answered from the instance's class scope — C2 gap 1 of #1283, `(Returns (Reference ?))` → `(Reference (Struct V<double>))`), **#1245** 2da974c6 (the C5 base-slot gate asks the RIGHT type: ONE predicate at both consumers, a hard refusal; the hole was pre-existing with any typed unrelated class; round 2 reads conversion-function templates off `ast_back`), **#1251** a8f294e3 (round 2: the NSDMI il leg per object through the block-scope builder; `at_global_scope` retired from `select_il_ctor` and two builder gates), **#1290 + #1285** 7a23b4e3 (ONE `build_brace_list_for_param` lifted from `lower_call_args`, asked by the operator-call arms and the aggregate-LHS `Assign` arm); ladder **336 → 322 = 322 + 0**, 0 non-lambda functions gaining, closures 108 → 100; comboI = **#1321** eb269463 (parser: `InitListRule`'s look-behind accepted only `=` — now the one `is_assign_punct` list, so `p += {10, 20}` folds), **#1312** bbcf35c3 (`lower_type_impl`'s alias chase never set `req.tu`, so two TUs' same-named unnamed-namespace aliases resolved to the FIRST TU's — `Box<__lambda_1>` built with `(Field f (Struct __lambda_0))`; ONE statement), **#1309** 092967a2 (five review rounds: two source-order picks — `try_instantiate_ctor_template` pass 1 and the #1238 by-name rescue's first-viable — now an [over.ics.rank]/3.2.3 stable sort whose +1 is an ALLOWLIST of provably non-const rvalues, and the rescue's multi-viable set through `repick_method_by_score`), **#1314** 0f56c017 (`nullptr_t` → `Pointer(Void)`; `ctor_param_score`'s nullptr_t recognition hoisted out of the `!pt` fallback), **#1316** 1da854d2 (a C-cast over a braced functional cast `(void)L{}` — `brace-construct-expr`'s `ok_prev` arm for a pending C-cast prefix, guarded for placement new; the shared predicate `paren_group_may_start_cast` deduplicated from two copies; the headline `(void)f();` never reproduced), and the std/atomic `__atomic_ref_arith` restore 9297f7e1 (the #1300 follow-up); ladder **322 → 324 = 324 + 0** — the +2 are #1309's OWN comparator lambda taking the local `Pass1Candidate` by reference (`(Reference ?).score`, the pre-existing #1296 gap), 0 pre-existing functions gaining. The ladder: **342 → 336 (comboG) → 322 (comboH) → 324 = 324 + 0 (comboI, the +2 named) at 9297f7e1** (342 at the day's start, bb35592c). Gates of the final main: unit 2261/0/4, FULL std 889/0/2, sweep 198/198, parser 42, scopes 42; `[key-stat]` 280/280 (unchanged). Method: Fable fixed the speller DRIFTs itself (#1306 + #1307 — one contract gap: cb105's literal rule is a PATH rule, an ARG position peels under every contract; the engine spells `decltype(<lambda>)`); the C5 hole #1245 turned out PRE-EXISTING (any typed unrelated class at a base slot), so #1311 opened no new path; the reviewers' notes were closed in the same wave where small (#1245 r2b by Fable in the agent's worktree) and filed where not (#1312–#1324). Filed #1312–#1324. Next: C2 gaps 2–3 of #1283 (template-for `auto&`; closure `T&` / `Ctx&` fields, #1058 / #1315); #1313 (an alias TEMPLATE reduced only by the hook — contract level); #1325 / #1332 (TU-local keys and the ten hand-built LookupRequests); #1319 (an interpreter HANG on same-named templates in two namespaces); #1328 / #1329 (a class prvalue discarded through a cast; a slicing cast); #1330 / #1331 / #1333; #1327 (std/map hinted insert); #1317; the #1241 retire residue (`viable>1` firings on assign_n_value.in); #1281.

**Night 09-07/08 22:08 → 06:08 (8 h, server UP but SHARED from ~01:00 with the owner's other jobs at load 15–18; three to four Opus slots + reviewers; the server as ONE job queue with COMBINED jobs) — the residue census of the 610 turned into landings.**
The night started from the final ladder's census by reason (610 at 7c66733a): the `stderr (no decl)` 180, `unsupported statement kind` 51, `(Reference ?).begin/.end` 18 + `std::move(cd)` 11, `p_ (no decl)` 18 were each attributed to ONE root before any agent ran (a 16-line single-TU repro for the binding cluster; std/atomic's circular specialisations; the parser's local-class declarator; and a tooling finding — under `--program` a Placeholder in a HEADER is attributed to the TU's primary file, #1281). Landed, every one reviewed (Opus, adversarial, shape-targeted probes; 2 of 12 fixes needed a round 2 from a REJECT), server-gated (unit + FULL std + sweep with every TIMEOUT re-run alone + `parser` + `scopes`) and laddered as COMBINED jobs judged by function: **C2a** 84739f3c (the per-request half-type census in `TypeArena` — the instrument of #1283: the C2 experiment of returning an honest null from `lower_type`'s Pointer / Reference arms showed a `(Reference ?)` was the REFERENCE BIT surviving a pointee that did not lower — with a null type a declared reference is COPIED instead of BOUND, silently; C2 becomes: three type gaps first, then the four declaration routes refuse a null-typed reference LOUDLY, then the arms, then the arena asserts); **#877** 61b279af (`stdin`/`stdout`/`stderr` at global scope through three using-declarations — ONE object per stream — plus the second layer the fix uncovered: lower_lambdas.cpp:765's `opaque` veto fired for a namespace-scope using-node, so one `using std::stderr;` in a header disabled alias replay for every later lambda in the TU, compiler.cpp 216 → 125 by judge); **#1241 part 1** f7ccecd0 (the alias-PEEL arms of the speller bypassed the CB-212 reduce hook, so `zoned_time::duration = common_type_t<…>` filed a DECOY `time_point<…>` key in which `Duration::min()` named nothing; a KEY change — 0 DRIFT on keys.in + 10 std corpora, keys never rise; but one new `>>> DRIFT` on a decltype-of-lambda alias key in the unit corpus, #1306, recovered by the retry ladder — the contract-level fix is next); comboD = #877 + #1241p1: ladder **610 → 424 = 424 + 0**, 0 functions gaining, closures none higher. **#1278** 4a532168 (`return {…}` / `u = {…}` / `f({…})` on a class with user-declared ctors through the ONE selector; `brace_list_is_ctor_selection` = #1271's refusal condition, one home; a deleted best match diagnosed), **#1265** a1edbfd0 (the `T(args)` temporary route ran its own ctor-pick chain MINUS #1128's rvalue-prefers-forwarding-template leg — the pick differed by DESTINATION; `select_init_ctor` everywhere, the leg extracted once for the two `new` routes; std/vector `emplace_back` forwards), **#1282** 58f15ad4 (two parser rules behind ALL 51 `unsupported statement kind` sites: a local class with a call-shaped declarator `} __bp(*this);`, and the pending C-cast defer for a typedef-name type — std/chrono:1571), **#1280** a4052fae (a structured binding over `*rit` was the VICTIM: `try_match_spec` never matched a partial spec SHORTER than the default-filled request, so `iterator_traits<T*>` lost to the empty primary; round 2 after a REJECT — ONE completed list `completed_spec_args` for matching AND partial ordering, with three commented refusals; plus one `reduce_alias_types_deep` on a CTAD guide result); comboE = the four: ladder **424 → 360 = 360 + 0**, 0 pre-existing functions gaining, closures none higher; the +1 is #1280's own code in `select_specialization` (`matches[i].spec` through a local struct — the pre-existing `member is not a data field` gap); the 72 "new sites" are header line shifts (lower_internal.h +37, std/vector +18: counts D = E). **#1292** 42aad70c (a local class inside a MEMBER function lost its constructor — `collect_functions` never walked member bodies; both walks now descend through `if` / `for` / `while` / `switch` / `try` bodies; a silent 21-vs-42), **#1284** 3d64c2a4 (std/atomic's circular FP `atomic_ref` specialisations — clang rejects the header — restructured on `__atomic_ref_base`; `difference_type` added per the review), **#1246 map half** 3376f3c7 (ONE consuming `_insert_at(pair&&)` with a move rotate-in, `emplace` / `try_emplace` / `insert(pair&&)` for map and multimap; the unordered_map deviation reverted — #1269 closed for real), **#1279 + #1270** 65bced2d (the last three request builders on #1242's helper: lower_type.cpp ×2 and `lookup_single_decl` inside `class_decl_for_type`); comboF = the four: ladder **360 → 342 = 342 + 0 at 65bced2d** (610 at the night's start; comboD 424, comboE 360, comboF 342), 0 pre-existing functions gaining; the +1 is `DumpGuard::~DumpGuard`, a local class's destructor #1292 collects for the FIRST time, at the pre-existing gap "a local class's member body cannot see a file-scope global" (#1311); closures by reason multiset none higher; unit 2210/0/4, FULL std 888/0/2, sweep 198/198 (every TIMEOUT re-run alone), parser 42, scopes 42. Filed #1280–#1310 (31: the residue roots, every review note and every agent's 'other bugs seen'; the HIGH ones: #1292 (landed), #1300 grandparent template-base member not found, #1303 `unique_ptr == nullptr` TRUE, #1306 the #1241p1 DRIFT, #1283 the C2 plan). Method lessons: attribute the census to roots BEFORE briefing (three of the night's fixes were single-TU repros written by the orchestrator in minutes); a patch cut from a worktree by `git diff` DROPS untracked new test files — `git add -N` first (comboE's server job gated the code without its pins); an agent given a RELATIVE deliverable path writes into its worktree's own gitignored run/local; the server is shared with the owner's other work — read its load before reading a TIMEOUT as a regression (an idle-Mac A/B on three TUs was the arbiter); a merge agent's rebased patch plus the individual reviewed patches land as separate commits in review order. Next: #1306 (the #1241p1 DRIFT, contract level) and #1307; #1283 (C2 in its new order); #1311 (the local-class file-scope lookup — a rung of the interpreter module would trap on it); #1251 (deferred); #1241 part 3 + the retire step (the remaining rescue firings are ONE shape); the silent-wrong-value bugs #1300 / #1303 / #1302; the brace-list follow-ups #1285 / #1290 / #1291; #1309; the std blockers #1273 / #1310; #1281 (tooling: header sites attributed to the TU).

**Night 09-07 00:44 → 08:44 (8 h, server UP, three Opus slots + reviewers, the server as ONE job queue with COMBINED jobs) — the queue drained, the `scopes` rung PASSED, four waves of fixes.**
Landed, every one reviewed (Opus, adversarial, shape-targeted probes; 8 of 15 fixes needed a round 2 or 3 from a REJECT), server-gated (unit + FULL std + sweep + both rungs) and laddered, judged BY FUNCTION with tools/ladder-judge.py: #1235 a0bc7d77 (the alias-typed receiver of a qualified call), #1238 9cc80686 (a QualifiedName callee spells the whole path; the unqualified rescue kept and censused), #1225 9600ba0e (two deduction-guide shapes), #1243 dee8d8ac (**the rung's MECHANISM 8**: an NSDMI brace list skipped [over.match.list] phase 1 — `vector<int> v_{7}` was size 7, `vector<const D*> reg_{nullptr}` a non-struct member trapping in `~SymbolTable`; root-caused on main in 8 lines), #1231 c34bfccc (mechanism 7 + round 2: the candidate set of `resolve_member_call` GREW with every materialised member-template instance until `pick_best` lost uniqueness — main had been right by luck), #1227 6ac6b855 (`T&` / `T&&` keyed apart), #1228 393b7da1 (the fast-path `<expr>` fallback retired: an unspellable argument is a loud refusal; 275 of 2327 TUs had carried the shared key; the slow path keeps a HEAD-qualified residue for one shape), #1241 part 2 aa8e4dfe (constructor overload resolution NEVER ranked a constructor — `param_type_at` read the FuncDef's ParamList slot for ctors; the by-name rescue's multi-viable picks 8129 → 1383 on the unit corpus; round 2 hoisted the ctor→Construct leg out of a callee-kind guard), #1242 26639e3f (a leading `::` was DELETED by the parser: `NodePayload::is_global_qualified` + ONE helper `apply_global_qualifier`; round 2 kept #798's TU filter and looked through a TemplateId), #1239 0f240008 (a member operator on a const receiver: the binders re-pick through the SAME `find_method` member calls use; rounds 2–3 gated the implicit-member leg on the member's LOWERED type), #1253 beab20c4 (the eight remaining request builders on the helper; `using ::Z;` had bound silently wrong), #1271 + #1244 7c66733a (the aggregate leg refuses a class with constructors loudly; the NSDMI brace list and the copy-initialised prvalue go through the one selector), #1246 (unordered_map half) 88f77f8f (std: `emplace` forwards, `try_emplace` new, the node constructed — the map twin was BLOCKED on two compiler bugs found and fixed the same night: #1269 e35747ad (`convert_arg_via_ctor` never converted a REFERENCE to a non-class type) and #1264 3c370737 (`static_cast<T&&>(call_returning_T_ref())` kept the callee's `T&` — not the dependent-type bug the issue theorised)). FINAL measurement = comboC's ladder at 0f240008 + comboC' = the landed main 7c66733a: **610 = 610 + 0 / 69 422 functions / 387 with Placeholders** (728 at #1203's ladder the night began from; the chain 728 → 646 (#1235 alone) / 673 (#1238 alone) / 727 (#1225 alone) → 622 (comboA) → 636 (comboB, no comboA) → 610), every gain of every combination attributed by function: #1227's and #1228's own traces at the `stderr` gap, #1228's refusals (`std::move(g_frame_dump)` over a `std::function`, a variant visitor lambda), #1227's `construct<path, string&>` filed apart over a pre-existing gap, #1231 r2's two `unordered_map<…, unique_ptr>` instances (gone with #1246), #1241's `[rescue-stat]` trace, and #1271's loud refusal on five of cpplet's own one-element brace lists (`{sv}` on `string_view` / `vector<string_view>` in preprocessor.cpp:1722, adl.cpp:34, overload.cpp:161/244, resolver.cpp:30 — lowered positionally and silently before; #1278). Gates of the final main: unit 2191/0/4, FULL std 878/0/2, sweep 198/198, parser rung 42, **scopes rung 42**. Method lessons: a COMBINED job (several reviewed patches, one gate + one ladder) is the queue's unit — 65 min per landing was the bottleneck; a patch cut before a landing needs a rebase pass (a merge agent, temporary commits in its own worktree); the per-function judge attributed every gain of a combination back to its patch by single-TU judges on main (the `<expr>` refusal's cost — `std::move(g_frame_dump)` over a `std::function`, a variant visitor — is the C-4 design, named per site); a reviewer's proposed hardening can re-create the regression it means to prevent (#1231 r2: `specialization_args` is set on generated instances too — measured, reverted). Next session: next rungs (`p1..p7` were the plan; the `scopes` probe passes — pick the next probe or run cpplet's own `main` on a real input under itself); #1241 parts 1/3 + the retire step (the substituted-parameter qualifier behind std/string assign/append/insert and chrono time_point); #1246's std/map twin (unblocked by #1264 + #1269) and reverting its #1269 deviation; #1228's slow path; #1278 (`return {…}` / brace-list arguments through the one selector — removes the five loud sites); #1251 (NSDMI il per constructor); #1279 / #1270 (the last global-qualifier consumers); the std blockers #1265 #1273; the server disk (99% full with other projects).

**Wave 09-06 15:37 → 21:40 (6 h, server UP, three to five Opus slots) — the
measurement of the day run and the key work that waited for the server.**
The measurement at 42220136: ladder **727 = 727 + 0** (vs 725 at 4e1df37e);
the per-function judge cleared all four day-run landings (0 gains) and
attributed the +3 to the CLEANUP 08dc2c7a — deleting an "unused" anon-namespace
`spell` twin exposed that cpplet resolved the QUALIFIED `canonical::spell(v, out)`
only through that twin: the resolver never pinned it (an alias-typed receiver
left `*ty` untyped) and lower_call's by-NAME rescue bound it to the wrong
function for months (#1235 → #1238, both fixed, both land next session).
The `scopes` rung PASSED mechanism 6 (#1140) and stopped at mechanism 7 — a
structured-binding name over a pair element is `(Reference ?)` (#1231, fixed:
the binding typing ran in `build_scopes` before the range-for desugar deduced
the iterator and was never re-asked). Landed, each reviewed + server-gated +
laddered vs 42220136 with the judge: #1202 5dbb909b (two scope-construction gaps; ladder 727 identical), #1215 1e87ee52 (a parser root: `T*&` outside parameter lists; round 2 for the for-header; ladder neutral), #1203 7c986fc8 (ONE `infer_decltype_type`; the `<expr>` collision behind it → #1228; ladder +1 own code), tools/ladder-judge.py 5c6106a8. The last laddered head is 7c986fc8's job: 728 = 728 + 0. #1231 (reviewed ACCEPT-WITH-NOTES) was REJECTED by its ladder — 716 = 716 + 0 but six Preprocessor functions gain `method not found` at every `synthetic_lexeme_storage_.emplace_back(…)` — and its server job advanced the `scopes` rung PAST mechanism 7 to teardown (mechanism 8: `~SymbolTable` → `~vector<const Declaration*>` `FieldAccess parent is not a struct value`). Next session: #1231 round 2 (the Preprocessor regression, then re-ladder), then #1227-rebased2 (already re-authored on #1231), #1225 r2 and #1235 and #1238 (reviewed, patches in run/local; each needs its server gate + ladder + judge), then the rung's mechanism 8.

**Day run 09-06 12:52 → 15:50 (3 h, server DOWN, the Mac's 24 GB fit
neither a rung nor a ladder) — four landings on LOCAL gates, every one
UNLADDERED until the next server session runs the ladder FIRST:**
**#1209** bcaf116f (`RuleResult::consumed` is a RAW span — ONE `raw_span`
helper for 7 sites; the reviewer proved template_id_typed.cpp:818 NOT
latent: `A<B<int>>& m` dumped a double `ReferenceType`), **#1205**
b2c9d3f3 (ONE [dcl.init.string] leg for 8 routes that stored the literal
POINTER into a `char[N]` member / NSDMI / namespace-scope array; round 1
REJECTED — the elision guard on node KIND broke pointer-array elision —
gated on the predicate), **#1217** 4e00cbdf (`operator W<int>()` dropped
its arguments: `operator-name` runs in the skeleton composer AHEAD of
`template-id-typed`; now deferred while the target grows), **#1140** cbc2435d
(the `scopes` rung's mechanism 6 reproduced in ONE TU — `vector<unique_
ptr<int>*>::push_back(&p)` ran the pointee's dtor: `class_of_operand`
peeled a Pointer for an already-deref'd `S**` receiver and the deref type
was one level short for `T*&`; two shared contracts `class_of_object_
operand` / `deref_result_type` replace them). Filed #1215–#1223. **Next
server session, first thing: the ladder and the `scopes` rung at HEAD —
four IR/parser landings are unmeasured whole-program.**

**Where the wave is.** 26 of 29 steps landed (table in §3); every delegable
step is done. B4 / B5 / B7 got their whole-program ladder on 2026-09-03 once
the server came back: **788 / 67 842 / 503 at 11ee7134** — Placeholders and
the census by reason+file IDENTICAL to cb7efa8b, +206 functions = the
B-steps' own code and synthesized members. The house rule is closed for
them. Landed on 09-03 through Opus fix agents + Opus reviewers + the full
server gate + a ladder: **#1149** (e747a602: the exception object is OWNED —
`ConsumerKind::ThrowObject`, the largest bypass left after B8, plus one
refcounted exception object per activation in the interpreter), **#1127** (dbf5cac6, the B6 residual: the late
`collect_classes` route now runs the two synthesis passes), **B8**
(4df7cc34), **#1128** (609d2789: ctor selection models [over.ics.rank]/3.2.3,
B6's mem-init refusal gone; ladder +6 = loud dead-body Placeholders) and **A9**
(fd63b69e: `Reach`, `qualified_name_per_component`, `fill_strips_nested`
and the dead `in_filled` plumbing retired — 0 diffs on 1480 unit + 306 std
`CPPLET_DBG_KEYS=all` captures, ladder 788 / 67 842 / 503 with the census
byte-identical). The delegation lesson: with the engine and the funnel in
place, the remaining steps are "route one more site through the existing
thing" and Opus does them — Fable reads verdicts and ladder deltas.

**Next session, in order** (updated 09-06 — items 1–6 below are the
history of how the list was worked; the LIVE order is: (0) the `scopes`
rung #1140 as the queue, picking up B residue and C-5b (#1193: the
scope-walk contract's cb105 refusal + the tree rewrite a speller may not
do; `alias_reduce_hook`'s alias-template leg) when the rung hits them;
(1) #1202 (a primary-body parameter name reads UNRESOLVED, not
DEPENDENT — the arm masks it), #1203 (`decltype` arguments spell as
`auto`: one key for two types, HIGH), #1204 / #1213 (member-alias
chains: the silent alias-vocabulary key; the guard's unpinned fallback),
#1205 (a `char[N]` member from a string literal never copies, HIGH),
#1207 (guides unranked), #1209 (`consumed` raw-vs-alive in two more
rules), #1211 #1214; (2) the B residue: `AssignRhs 216`, #1174/#1163,
catch-by-value; (3) C2, C6, the four remaining A9 data):

1. **Server hygiene (learned 09-03, costs an hour if forgotten).** The gate
   dirs' `origin` is the LOCAL hub `/root/cpplet-hub.git`, not GitHub —
   push main there first (`git push root@78.46.173.242:/root/cpplet-hub.git
   main:main`) or the gate silently measures the OLD base (it did: 2002 vs
   2018 unit inputs was the tell). The scripts in `run/local/b4/` now fail
   loudly: `FETCH-FAILED`, `BASE-MISMATCH` against `EXPECT=<hash>`, `-` as
   the patch argument = no patch. A ladder is ~39 GB resident and ~50 min,
   a rung ~23 GB: never run a ladder and a rung together on the 61 GB box
   (it swapped on 09-03 — `remote-chain-2.sh` is the sequential pattern).
   `pkill -f <pattern>` kills your own ssh shell when the pattern appears
   in the same command line — use the `[b]racket` trick and never echo the
   pattern (a stub write with the name in it did it once). Long server
   steps go under `nohup`; a poller can launch the next chain itself.
2. **B8 — landed 4df7cc34 (09-03)**; what it left: (a) B5's
   `decline_unconstructible` — DONE 09-04 (the declared object no longer
   declines an unconstructible class; the trait is gone, only its
   deleted-pick report survives as `report_deleted_pick`). Census
   `VarDeclInit bad 206 → 5` (the 5 = the dtor-only `materialize_bitwise`
   arm), every other row identical; +33 loud Placeholders on
   cps_interp.cpp, all ONE new reason in `vector`'s three `const T&`
   overloads instantiated for a move-only element (dead bodies clang never
   instantiates). The flip FOUND one real bug and it is fixed in the same
   step: #1158, the memberwise copy/move body gated its array arm on the
   DEFAULT-construction predicate, so a class with an array member whose
   element has no default ctor got no synthesized copy ctor at all and was
   copied bitwise (`std::array<T,N> b = a;` is the mainstream face). The
   wider synthesis then exposed two more, also fixed here: **#1160** (an
   IMPLICIT copy ctor must not make a class a non-aggregate —
   [dcl.init.aggr]/1 — so `W w{{I(3), I(4)}}` stays aggregate init) and
   **#1161** (above `kArrayMemberUnrollLimit` the copy/move body is a
   counted LOOP, not a decline). Landed a77a9883 (night 09-04, 3 review
   rounds); ladder 851 / 68 200 / 564 vs 795 / 68 198 / 509: +54 = the
   one loud reason (18 move-only element types × 3 dead `vector` bodies),
   +3 = the patch's own new lower_collect.cpp calls hitting the
   pre-existing `call_stmt`/`slot_lvalue` self-interp gap; left: #1163
   (no unwinding of already-built array elements on a throwing element
   ctor), #1161's kind-0 half.
   (b) `throw x;` runs NO copy constructor (#1149, 12 804
   `to_rvalue` calls at ONE site — the biggest remaining bypass; a new
   `ConsumerKind::ThrowObject` row of the funnel) — DONE e747a602; what it
   left: catch-by-VALUE is still a bitwise parameter image (the second
   consumer), #1155 + #1156 — DONE f7d99a9f (night 09-04: the holder count
   is the one lifetime authority; #1159 = an abandoned unwind drops its
   holder), #1157 — DONE 5a17608a (a `nullptr` argument binds a `nullptr_t`-alias
   ctor parameter on a null-constant bit; the #801 explicit hatch dropped;
   #1164 #1168 #1169 #1170 filed around it); (c) the three `decay` positions parked behind
   #1150 — DONE 09-04 evening: ONE `contextual_convert(expr,
   BuiltinOperand{Integral,Bool,Pointer}, what, src)` (lower_byval.cpp,
   `decay`'s other half) applies a user conversion function at the five
   built-in operand positions over the class AND its bases, the three
   parks are armed, so `decay`'s refusal fires only on a class with NO such
   conversion; two distinct destinations = loud Placeholder (stricter
   than clang's rank-based pick — #1178 with the review's two other
   notes); 3 review rounds, each REJECT a valid program (an inherited
   conversion at `delete`; `explicit operator int()` at `Bool`; hiding
   keyed on the NAME, which cpplet spells `operator int` for `operator
   long` too); (d) the
   residual census rows are NAMED: `AssignRhs 216` = the funnel's missing
   assignment leg (ownership.md step 6, #1151 is the std face of it),
   `VarDeclInit 5` = the D5 dtor-only arm; `ReturnValue 6 → 2` and
   `MaterializeInit 7 → 4` — DONE 09-04 (B8 (d): `build_returned_aggregate`
   goes THROUGH the funnel as a prvalue `ExprBlock`, `lower_return` falls
   through to B4's `own_into`; the verifier learned two proved-true
   classifications; the residue is per-site: `return block;` of a
   `unique_ptr` named in an if-condition, and cps_interp.cpp's
   `Value::payload` variant temps); the memberwise seed is an exemption
   (`exempt memberwise-ctor seed = 1277`). Found on the way: #1173 (a
   DISCARDED class prvalue is never destroyed — high), #1174.
3. **A9 — 4 of 9 data retired (fd63b69e 09-03, e7f5c41d 09-04); four
   left** (`Fallback`, `FillHead`, `TruncatedLeaf`, `strip_filled_set`) —
   each alone, the 1492-unit + std capture recipe (`run/local/
   1049-a9-capture.sh`, `1049rv-stdcap.sh` — and tests/std/algorithm MUST be
   in the std corpus: it is where the `FillGap` regression hid), retire only
   byte-identical AND ladder-not-worse. `FillGap` is the exception: measured
   in full on 09-04 as its own laddered step (owner's call) and STOPPED for
   real — with the datum gone a head with no primary takes `apply_fallback`
   → `base_of`, right for a CLASS-nested head (`Outer::Searcher<…>` now
   HITS — the improvement) but wrong for a `::std` one (`default_searcher`
   is filed BARE per #1025/#989 → a lookup that hit now MISSES, two
   std/algorithm tests trap). The root was #1172 — LANDED 09-04 (the truncated leaf
   takes the prefix from the PATH's pin; the guard could never fire because
   the leaf NameRef carries no `resolved_decl`), ladder-neutral (859,
   census identical), 2 of 1893 captures moved, both improvements — and
   the retirement re-measured ON TOP still regresses std/algorithm: a
   `::std` head has no primary parameter list, takes `apply_fallback` →
   `base_of` and never reaches the truncation. **`FillGap` stays for a
   reason** (spellers.md A9d); the A9 remainder is the other four data.
   #1172's own family left #1175 (outer a class template: needs the outer
   INSTANCE in the key; the key-site owner walk vs `spell_owner_class_prefix`
   are two contracts by design — measured, 66 captures worse the other
   way), #1176 (an instance filed under the FIRST same-named owner), #1177
   (a call through an alias-typed variable); 1172b (three-level nesting:
   `materialize_one` spelled the KEY's owner prefix one level up where every
   lookup rung asks the full chain) LANDED 09-04 evening, ladder-neutral
   (859, census identical), 3 of 1520 captures moved, all improvements.

4. **A6 — #1037 — DONE 74fac384 (night 09-04)**: `ir::Class::name` is the
   registry key through the ONE `spell_owner_class_prefix`; 121
   `Class::name` reads audited, 18 migrated to `Class*` identity or the new
   exact `Class::leaf`; 4 goldens re-blessed as pure qualification (260
   dumps differ by qualification only); ladder-neutral (852, +23 own
   functions). Round 1 dropped a namespace-scoped base mem-init silently —
   fixed by resolving the base by class identity. Left: #1167 (a
   function-local class still shares its name/`type_info` with a global
   one).
5. **C4 — the ROOT fix, owner's decision 2026-09-05 («только правильный
   вариант C, всё остальное костыли»)**: design in
   `docs/design/consolidation/instance-aliases.md`. The 08-30 diagnosis
   was half wrong — instances DO own their alias decls (the graft at
   instantiate.cpp:4341 goes through scope_builder); what is missing is
   dependent-ness flowing through DECLARATIONS (`Declaration::is_dependent`
   is stamped on template params only, so `using iterator = T*;` in a
   primary is "concrete" and `reverse_iterator<iterator>` is requested
   from the primary's body = the decoy) plus pins crossing the template
   boundary (CB-75 drops them for ONE scope). Steps C-1a (dependent
   aliases) → C-1b (dependent nested types/members) → C-2 (no pin survives
   the boundary) → C-3 (keys; the #405 alias-name contract measured) →
   C-4 (the #854 gate becomes an assertion) → C-5 (retire
   `reduce_member_alias_args`, `alias_reduce_hook`, D7). Instrument first:
   #1179, the TWO-NUMBER ladder (`concrete` may not rise, `dependent` may
   only fall). **Night 09-05 (10 h) landed #1179 (baseline 866 = 797 +
   69), C-1a (#1067 #1182), C-2 (#1066), C-1b, C-3b (#1186), C-3 (#1175
   #1176) and #1173 — the ladder chain in §4; `[key-stat]` 404 → 372.**
   Left, in order: **C-4** with TWO rules — (a) `materialize_one`'s
   dependent-key refusal is an assertion once the corpus's `dependent`
   bucket is 0 (it reads 36 after C-2; the residue: `basic_fixed_string
   <CharT, <expr>>`'s NON-TYPE `<expr>` argument escaping the #854 gate,
   the SCOPE-2 hatch accepting a dependent ALIAS as a "pure renaming"
   (`gcd<R>`), #992's explicit-TemplateId scan leaving the pack unbound,
   an ownerless key raised inside another primary with no
   `outer_use_site`), and (b) a key is NEVER filed holding a NameRef that
   denotes a per-instance object (#1189's cast / constexpr-call / cross-
   instance initialisers, #1187's enumerator) — plus the `args_are_
   concrete` unresolved-name decision; **C-5** — retire `reduce_member_
   alias_args`, `alias_reduce_hook`, `reduce_sibling_alias_template_args`
   by the A9 recipe, make the two silent depth cuts loud (8 hops in
   `try_reduce_alias_template_id_impl`, 4 in `peel_alias_target`), D7;
   **`Alias::PeelNone` retirement as its own laddered step** (measured:
   7 improved captures, 0 keys removed, no golden moves); **#1190** (a
   non-template nested class of an instance shares one IR name — drop
   the `<` gate in `qualify_class_names`, two goldens move by
   qualification); #1188. The measurement rule the night taught: compare
   the CONCRETE bucket BY FUNCTION per TU, never totals (C-1a's round 1
   hid a +9 inside falling totals). Closes #1066 #1067 #1175 #1176 #1186
   (done); #991 #992 close with C-4. **Night 3 (09-05/06) closed the
   family to its floor: #1192 (pins + rule (a) armed), #1201 (SCOPE 2
   retired, refusal at the roots, the assertion armed, `dependent` = 0 by
   construction, #1179's stamp retired), C-5a (the engine leg + one
   retirement; C-5b = #1193 stays open), #1191; the ladder chain in §4.**
6. Then, unordered: **C2** (stop minting half-types — the `lower_type.cpp`
   producers), **D7** (alias-dedup reconciliation, merge_program vs
   scope_builder), **B6 remainder** (#1127 #1128 #1129 — root causes
   outside B6, ownership.md §Migration 6), **C6** (the census as a check
   before `lower_to_ir`; after C2–C5), **#1120** (the parked C5
   class-operand arm; flips when its producer list is fixed).

**The protocol every step follows** (it caught something on every step of
08-30): A/B on a same-base `cpplet.prefix` (`--dump-tree-ir` under
`CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all`, stdout+stderr+exit) → independent
adversarial review by a FRESH Fable subagent (its worktree is cut from the
session-start commit, not HEAD — `git checkout --detach <HEAD>` first) →
gate: unit + FULL std + sweep with every TIMEOUT TU re-run alone + rungs →
ladder for ownership/key changes → commit on main → `tools/gh-close.sh`.
Goldens only after reading the diff; new tests return 42 / fail from 50.
Never `git stash` in a worktree; `git worktree add` under `.claude/` is
refused by the sandbox — use `/private/tmp/claude-501/<name>-wt`.

## 1. Why a wave, not another bug night

Two night runs (08-27, 08-28) closed 21 issues and filed 43. Of the 28 filed
on 08-28, three were regressions we introduced (#1040, #1033-1, #1042); the
rest were pre-existing bugs the adversarial reviews *found*. So the count
was not decay — but the SHAPE was: every fix of the night sat on one of
three shared contracts, and each fix touched one more copy / one more route
of the same contract. The wave removes the copies instead of fixing routes.

| family | contract (as it was on 08-28) | closed by the wave | still open on it |
|---|---|---|---|
| A — instance-key spellers | "spell a type into the registry key" existed 4× (engine, overload walk, deduce, five IR heads) + 6 frame copies + 4 fill / 3 strip impls | #1021 #1025 #1026 #1029 #1030 — ONE engine now (A1–A5, A7, A8); A9 retired 3 of the 9 A4 data | #1037 (A6), #1131 #1136 #1137 (A8 residuals), A9 remainder (6 data) |
| B — ownership funnel | "put a class value into a slot" — the funnel existed but 12 of 24 routes bypassed it; 5 classifiers, 5 lifetime mechanisms | #1042 #1039 #1019 #1002 #1001 #1044–#1048 #1017 #1123 — one `own_into`, one `FullExprFrame` (B1–B5, B7, B6 partial) | #1035 #1033 #1028 #1005 #1003 #966 #1129 #1144 #1147 #1148 #1150 #1151 #1154 #1155 #1156 #1157 (catch-by-value is the throw side's second consumer) |
| C — untyped operands | semantics leaves `(Reference ?)`/null types; 51 class-deciding consumers folded "unknown" into "not a class" | #1032 #1036 #997 #1041 — `ClassAnswer`, `require_typed`, census (C0, C1, C3, C5) | #1008 #991 #992 #1066 #1067 #1120, C2, C4, C6 |
| D — duplicated predicates | 14 clusters incl. 2 proven disagreements | #1017, #1052 (D1 D2 D4 D5 D6 D8) | D7 |

Footprint when the wave opened (ladder at 9200749b): 911 Placeholders /
65 988 functions / 608 with Placeholders. Last good ladder: **788 /
67 636 / 503 at cb7efa8b** (2026-08-30 night) = **788 / 67 842 / 503 at 11ee7134** (2026-09-03: B4/B5/B7 measured — Placeholders and the census by reason+file IDENTICAL, +206 functions = the B-steps' own code).

## 2. Target designs (one paragraph each; details in the reports)

**A.** One recursion, contracts as data: `canonical::spell(node, Contract,
out, Pos)`. `Pos ∈ {Head, Arg, PathFirst, PathRest}` is threaded by the
recursion, so "a leg that drops the qualification flag" (#1040, #1043) is
unrepresentable. `Contract` presets encode the contracts that exist for a
reason — `scope_walk_path()` = `Alias::PeelNamespaceScope` (cb105: class-
scope aliases stay bare), `as_registered()` = `Alias::PeelNone` (#405) +
`Contract::Path` + `prefix_real_class_only` (#946), `registry_key()` =
`PeelAny` + CB-212 hook; fill/strip are `Defaults::{Fill,Strip}` under
`scope_walk_fill()` / `scope_walk_strip()` / `lookup_fill()` / `ir_fill()` /
`ir_strip()`. The `bare head + args` frame is ONE `spell_template_id`.
Structural keys are NOT this step (the string is the symbol-table bucket,
`ir::Class::name` and `type_info::name`); the `KeyId` intern +
`CPPLET_DBG_KEYS=1` miss-explainer is the cheap middle. *As landed:* there
is no `Pos::Wrapper` (wrappers and the alias peel are transparent — the
stronger form); the six fill/strip copies did NOT agree, so A4 recorded
their disagreements as `Contract` data (`DefaultsAt`, `FillGap`,
`Fallback`, `FillHead`, `head_verbatim`, `strip_filled_set`,
`fill_strips_nested`, `qualified_name_per_component`, `Reach`,
`TruncatedLeaf`) rather than reconciling them — A9 deletes them on evidence.

**B.** `own_into(raw, target, src, ConsumerKind, SlotPolicy, InitCategory,
into) → OwnedValue` — the only producer of a class value in a slot;
`OwnedValue` cannot be fabricated outside lower_byval.cpp; per-consumer
behaviour is an `OwnTraits` row (slice, peel order, bitwise materialise,
NRVO, conditional elision, decline-unconstructible), never a code path;
`InitCategory` is [class.copy.elision]/3 computed ONCE at the consumer
(clause (e)); `SlotPolicy ∈ {FullExpr, ConsumerOwns, ElidedInto,
ModuleStatic}` + `FullExprFrame` / `SpanFrame` (`FrameKind{FullExpr, Scope,
Speculative}`) replace the bool-at-mint + revoke + RAII frame +
`Return::var_ref` stamp + retarget; `classify_arg` is the one classifier.
The census (`CPPLET_DBG_OWNERSHIP=1`) states the invariant it could not
before: *at most one owning copy between the source glvalue and the slot*,
over every consumer kind, with `funnel-issued=N` beside `checked/bad`.
Still to come (B8): `to_rvalue` refuses a by-address class outside the
funnel; `mint_temp` is the only temp minter.

**C.** `ClassAnswer ∈ {No, Yes, Unknown}` replaces the `Class*` predicate
that folds Unknown into No; `require_typed(node, TypePos, what, src)` at
every type-deciding consumer returns the #979-spelled Placeholder to emit;
`pos_exempt` encodes the legitimate unknowns (dependent-key bodies,
`va_list` stubs, discarded values, unevaluated operands, nodes already
under a Placeholder, all-literal operands); `CPPLET_DBG_UNTYPED=1` counts
what gets through, exempt vs not. **Rule learned in C5:** arm a consumer on
the `Yes` half only; arming on `Unknown` turns producer debt into traps on
valid programs (four chrono/typeinfo programs, the `parser` rung on a
correct `pair` image) — park such an arm behind a named constant citing an
issue (#1120). Producers: stop minting half-types (C2: `lower_type.cpp`
returns null instead of `(Reference ?)`), then dependent-key hygiene (C4:
#991, #992; `Function::key_is_dependent` makes the census's exempt split
exact).

**D.** One header per phase for the named predicates (`ast_helpers.h`,
`scope_predicates.h`, `rule_helpers.h`, `callable_select::
ctor_has_runtime_body` as the one ctor-callability impl, one
`reject_if_untyped_by_address` for the funnel); the alias-dedup pair
(merge_program vs scope_builder) reconciled, not merged (D7). Where two
copies provably DISAGREED (`rhs_value_category` ×5 rows) the divergence is
kept under a `DIVERGENCE kept` comment, because reconciling changes which
`operator=` a real assignment picks — the fix is the `punct_id` landmine
(stamp the four semantics-side `ReferenceType` builders), not either reader.

## 3. Steps — status

Order was: instruments → hoists that cannot change output → known bypasses
as ordinary issues → contract moves. Every step = one commit, gated as §0
says; "byte-identical" means the `--dump-tree-ir` A/B over the named corpus
had 0 diffs and no golden moved. Landing evidence per step:
[landing-log.md](consolidation/landing-log.md).

| step | what | status | commit (2026) | detail |
|---|---|---|---|---|
| A7 | `KeyId` interner + `CPPLET_DBG_KEYS=1` miss-explainer | done | e8e05d5d 08-28 | `src/semantics/key_id.{h,cpp}`; `[key-stat]` = 449 keys on `keys.in` |
| B1 + C0 | ownership census over every consumer kind; untyped census | done | 9fcb9917 08-28 | baselines in landing-log item 1 |
| A1 | engine on `Pos`/`Contract`, presets declared | done, byte-identical | 43114f2c 08-28 | spellers.md step 1 |
| D1 D2 D5 | `ast_helpers.h`; one `peel_cv`; one ctor-callability | done, byte-identical | 0fdfc632 28860ad5 08-28 | #1052 |
| D8 | `scope_predicates.h`; `rhs_value_category` partial hoist | done, byte-identical | de369f60 08-28 | dups.md D8 truth table |
| C1 | `require_typed.h`, `ClassAnswer`, `class_of_operand` | done, byte-identical | 44015e03 08-28 | untyped.md step 1 |
| D6 | one condition-keyword look-behind (7 copies, live bug #1017) | done | f46eea66 08-28 | #1052 |
| #1044 | `own_conditional_arm` guard + [expr.cond]/4 target | done | 08-28 | gap closed, no corpus hit |
| B2 | `own_into` / `OwnedValue` / `SlotPolicy`; funnel-issued census arm | done, byte-identical | 5e578a23 08-28 | ownership.md step 2 |
| D4 | `reject_if_untyped_by_address` named | done, byte-identical | 3c8201cb 08-29 | tripwire test `untyped_arm_trivial_class_not_refused` |
| A5 | `spell_template_id` for the five inline frames | done, byte-identical | 47d7c17f 08-29 | also 4 truncated-key probes deleted |
| A2 | overload's scope walk → engine (`scope_walk_path()`) | done, ladder-neutral (791) | e3dc180e 08-29 | −262 LOC; one test's IR simplified |
| B3 | element/field bypasses + #1042 #1045–#1048 #1039 #1053 #1054 #1057 | done | 5ac461dd 08-29 | ownership.md step 3; selector side #1062 #1069 #1071 #1086 #1091 #1107 |
| C3 | top producers #997 #1036 #1032 | done, ladder −130 | 7b0c2f9b 19b0c2ad 50618593 08-29 | residual clusters = C4 (#1066 #1067) |
| C5 ×4 | loud consumers in lower_call / operators / stmt / class_init+collect | done (one arm parked, #1120) | 16a6ff9a 32f621da bb1e4c27 88ac8318 08-29/30 | untyped.md step 5; appendices `run/local/1051-c5-*-appendix.md` |
| A3 | deduce → engine (`as_registered()`, `Contract::Path`, `Defaults::Strip`) | done, output moved ONE shape (wide-char `basic_string::append` hang fixed) | 92273ed1 08-30 | `run/local/1049-a3-appendix.md` |
| A4 | fill/strip → engine; the copies' disagreements as `Contract` data | done, byte-identical (1412 captures) | 057fa46a 08-30 | `run/local/1049-a4-appendix.md`; spawns A9 |
| A8 | policy one-liners #1021 #1025 #1026 #1029 #1030 | done | a1b3d581 b0104236 de53f74c 5be756ee d25c53e4 08-30 | residuals #1131 #1136 #1137 |
| B6 | new-expr / mem-init fallback | **done** — the refusal at the mem-init site is GONE and every residual landed | 86e6a4ed 08-30; #1127 dbf5cac6, #1128 609d2789 09-03; #1129 6c189303 09-04 | ownership.md §Migration 6 closed: #1129 = the mem-init entry passes the initializer expression, [expr.ref]/6 under `MemberProof`, the const veto in both routes, `ir::Field::is_const` (4 review rounds); left #1165 #1166 #1171 |
| B4 | return object through the funnel; NRVO/conditional elision as traits | done, ladder-neutral (788, census identical by reason+file, 09-03) | 1fedd245 08-30 | census `ReturnValue bad 904 → 6`; closes #1019 #1123; filed #1141–#1143 |
| B5 | declared object through the funnel (`into = v`), one IR form | done, ladder-neutral (788, census identical by reason+file, 09-03) | d361c58a 08-30 | census `VarDeclInit bad 238 → 200`; interp `in_place_init_var` / `construct_slot` |
| B7 | one lifetime authority `FullExprFrame` / `SpanFrame` | done, ladder-neutral (788, census identical by reason+file, 09-03) | 3b131f4a 08-30 | closes #1001 #1002; filed #1144–#1146; ownership.md step 7 |
| B8 | close the door: `make_temp_slot`/`commit_temp` + `TempSpec`, `decay` refuses at 9 positions, seed exempt | done (Opus, 2 review rounds), ladder +1 = the census `fprintf` (#877) | 4df7cc34 09-03 | `run/local/1050-b8-appendix.md`; #1150 done 09-04 |
| B8 rem. | the declared object stops declining (`decline_unconstructible` retired; `report_deleted_pick` is what is left) + **#1158** (memberwise copy/move of an array member no longer needs the element's DEFAULT ctor), **#1160** (an implicit copy ctor does not make a class a non-aggregate), **#1161** (above the unroll bound the memberwise body is a LOOP) | done, ladder OWED | 09-04 | census `VarDeclInit bad 206 → 5`; +33 loud, one new reason, dead `vector` bodies |
| B8 (d) | the returned aggregate goes THROUGH the funnel (`build_returned_aggregate` → prvalue `ExprBlock`, `lower_return` falls through to B4's `own_into`); two proved-true verifier classifications; residue named per site | done, ladder 861 / 68 241 / 571 (+1 census `fprintf`, +1 own `std::function` callback at the `f (1 args)` gap; 09-04) | 09-04 | census `ReturnValue bad 6 → 2`, `MaterializeInit bad 7 → 4`; round 1 REJECTED for hand-stamping the funnel's marks; filed #1173 #1174 |
| #1150 | user conversion functions at the five built-in operand positions — ONE `contextual_convert` over the class and its bases; the three B8 parks armed | done (Opus, 3 review rounds), ladder-neutral (859, census identical, +8 own functions; 09-04) | 09-04 | 16 tests; census diff 0; `run/local/1150-appendix.md`; left: #1178 (rank over the built-in candidate, `operator int&()`, scoped enum at a count) |
| #1179 | the TWO-NUMBER ladder: `Instance::key_is_dependent` → `Function::key_is_dependent` stamped once at `materialize_one`; census / ladder / tu print `concrete` + `dependent` | done (Opus, 1 review round), baseline 866 = 797 + 69 | 09-05 | measurement only (IR byte-identical bar the header token); the C steps' rule: `concrete` may not rise, `dependent` may only fall; #1180 |
| #1173 | a DISCARDED class prvalue is an object with a destructor: `ConsumerKind::Discarded` + `own_discarded_value` at the four discarding positions | done (Opus, 1 review round), ladder-neutral (866 = 797 + 69, +1 own function) | 09-05 | census row `Discarded` at bad=0, every other row identical; filed #1181 #1183 #1184 #1185 |
| C-1a | dependent ALIAS declarations (`mark_dependent_aliases`; the resolver clears a stale flag in instances; `try_reduce_qname_member` chases alias→alias; round 2: the #1182 guard) | done (Opus, 2 review rounds), ladder 840 = 801 + 39 vs 866 = 797 + 69 | 09-05 | `[key-stat]` 404 → 374; the byproduct tests fixed at the root; concrete +4 = decoy bodies keyed by an INSTANCE's alias NAME migrating buckets (`Alias::PeelNone`, C-3); no reason text new; closes #1067 #1182 |
| C-2 | no pin survives the template boundary: `scope_inside_template` (scope.h) is the ONE predicate, CB-75 + `injected.primary_class_scope` deleted, `mark_dependent_aliases` covers every scope, `canonical::AliasExpansionGuard` (Declaration-keyed, NO depth backstop by design) | done (Opus, 2 review rounds), ladder 828 = 792 + 36 | 09-05 | concrete −9, dependent −3, 42 decoy functions gone; the reviewer ran the FULL std; closes the cb74 `D` decoys |
| C-1b | dependent NESTED TYPES and MEMBERS (`mark_dependent_nested_types`, `collect_dependent_members`, ONE fixpoint with the aliases; one src file) | done (Opus, 1 review round), ladder 829 = 793 + 36 (combined job with C-3b) | 09-05 | two miscompilations fixed (prefix 1 → 42); 18 goldens = pure `dependent` markers; per-TU byte-identical on cpplet's own source; #992 itself is C-4's; the `Arr<n>` collision → #1186 |
| C-3b | a NON-TYPE argument spells its per-instance VALUE: `materialize_one` folds the instance tree with the ONE folder `fold_template_arg_constants`; `eval` learns a constant-object NameRef and `sizeof` | done (Opus, 1 review round), ladder 829 = 793 + 36 (combined job with C-1b) | 09-05 | #1186 closed; std captures byte-identical; residue #1187 (enumerator) #1189 (unfoldable initializer); ~+10 % compile on map tests |
| C-3 | keys spell what the instance names: #1175 (1) = request ORDER (the nested TemplateId dequeued before its outer instance exists → a progress-bounded wait; the key site walks the whole owner chain) and the IR-name collision (`qualify_class_names` skipped every name with `<`; key and IR name are ONE string by construction; a qualifier-prefixed class probe in `lower_type`); #1176 = the head's own `resolved_decl` picks the primary; `Alias::PeelNone` MEASURED and KEPT | done (Opus, 2 review rounds — round 1 REJECT: the test could not fail and the second owner ran the first's body), ladder 830 = 794 + 36 | 09-05 | 14 reviewer probes match clang; IR-name = key on 297 names; residue #1190 (non-template nested class of an instance), F5 → C-4 |
| C-4 | rule (a): three of four `dependent` residues closed at their sources (`arg_has_no_identity` at the #854 gate — the deduction-guide debris, #1191; #992's explicit prefix; F5's ownerless request refused); rule (b): a per-instance non-type argument folds (cast, enumerator) or is REFUSED loudly, never a bare-name key | done PARTIAL (Opus, 3 review rounds; the SERVER GATE stopped round 2 — the full std trapped std/variant/visit_basic and `holds_alternative<Value*>` was lost: the #992 explicit-prefix rule DROPPED, rule (a) narrowed to non-type positions, the enumerator fold restricted to per-instance enums), ladder 822 = 786 + 36 (concrete −11, 47 decoys gone, +3 own `stderr` prints) | 09-05 | the assertion NOT armed: the residue (35) is SCOPE-2's bare renaming kept on purpose — owner decision; #1192 blocks "unresolved = dependent"; closes #992 #1187 #1189 |
| C-5 | retirements by the A9 recipe: `reduce_member_alias_args`'s 4 sites + `_all` retired, three reducers STOPPED on evidence (one engine gap, #1193 = C-5a); both depth cuts loud; D7 = one `alias_decls_equivalent` | done PARTIAL (Opus, 1 review round), ladder 833 = 797 + 36 (+3 = own code at pre-existing gaps, +188 own functions) | 09-05 | std captures 0 diffs; #1194 filed |
| #1184 | a TEMPORARY's cleanup is armed when its constructor RETURNS: `emit_frame_temp_dtors` is THE closer for all five frame-closing routes, `construct_calls_ctor` the ONE predicate for stamping and arming; `byval_param_throw.skip` (#1003) deleted | done (Opus, 2 review rounds), ladder-neutral (833 = 797 + 36, +134 own functions) | 09-05 | 1456 dumps byte-identical (payload stamps only); #1174's two faces and #1163 measured, not fixed; filed #1199 #1200 |
| #1192 | three phase-1 pins (closure type born after `mark_dependent_names`; enum type pinned at the enclosing class; a class name hidden by its base's inherited CTORS — a lookup bug) + C-4 rule (a) ARMED (`mapping_binds_unresolved_name`); round 2 = a `ParamDecl` contributes its TYPE only (the per-function judge caught `function<void(string_view message)>` losing `operator()` whole-program) | done (Opus, 2 reviews + a delta review) f3379b91 | 760 = 724 + 36 vs 822 = 786 + 36 | keys.in 368 → 342 (26 decoys) |
| #1201 | SCOPE 2 of the #854 gate DELETED (cb130 measured: the hatch's reason died with C-1a/C-2), the dependent-key refusal at the SIX request roots behind ONE predicate `request_key_is_dependent`, the gate ARMED (loud internal invariant), the #1179 stamp retired (0 disagreements over 2987 inputs), `reject dependent-key` 75 701 → 0 | done (Opus, 1 review; rebased onto #1192 by a merge agent) f2ca3ff6 | **720 = 720 + 0** | keys.in → 315 alone, 289 with #1192 |
| #1191 | a deduction guide in DECLARATOR form parses (close_frame silhouette `template<…> NAME (`; func_param_rescue's guide context; the rule's `consumed` as a RAW span — an infinite hang; apply_ctad's decayed literal) — ONE `DeductionGuide(TemplateParamList, ParamList, TemplateId)` | done (Opus, 1 review) 4f62178c | 760 (neutral) | #1205–#1210 filed |
| C-5a | the ONE engine peels an instance's member alias (`peel_alias_target`'s QualifiedName leg → ONE environment callback `reduce_member_alias_for_key`, no registry door); `try_reduce_alias_nameref`'s spelling site RETIRED byte-clean; two retirements STOP with shapes (C-5b); cyclic aliases cut LOUDLY by `MemberExpansionGuard` keyed on the primary Declaration + args + member | done (Opus, 5 rounds / 4 reviews) 4e1df37e | 765 = 729 + 36 vs 760 (+5 own code at pre-existing gaps, #1214) | #1204 #1212 #1213 |
| #1202 | two SCOPE-CONSTRUCTION gaps (the forward→definition upgrade of a class template registered members under the FORWARD decl's parameter scope; an inline friend's scope parented at the namespace) — a primary's parameter names now VISIBLE; `reject unresolved-name` on keys.in 38 → 20 | done (Opus, 1 review) 5dbb909b | 727 identical | #1225 #1226 #1229 filed; stays open for the parser survivors |
| #1215 | a PARSER root: `pointer-type` folded `T*&` only inside a parameter list — `Box*& operator[](int)`, `int*& q = p;` were SILENT no-parses; round 2: the `;` arm needs a declaration-capable parent (a for-header condition `a * &b` is not a declaration) | done (Opus, 2 rounds) 1e87ee52 | 727 neutral | #1230 filed |
| #1203 | ONE authority `infer_decltype_type` for a `decltype` template argument; the real hole was `spell_with_st`'s `<expr>` (ONE string for every unspellable argument → one instance) | done (Opus, 1 review) 7c986fc8 | 728 = 728 + 0 (+1 own code: an unpinned qualified callee, the #1235 family) | #1227 #1228 filed |
| #1231 | the `scopes` rung's MECHANISM 7: structured-binding typing re-asked inside the resolve/auto fixpoint (`type_structured_binding_names`); tuple-like sources REFUSED by the arity guard | done (Opus, 2 rounds: round 2 = the member-template candidate set grew per materialised instance, `resolve_member_call` drops generated specializations when a primary survives) c34bfccc | comboA 622 = 622 + 0 at 9cc80686 (its +2 `unordered_map<…, unique_ptr>` attributed; #1246 removes them) | #1234 #1236 #1248 #1249 #1250 filed |
| #1227 | the ONE speller's ReferenceType arm reads `punct_id` (`T&&` was keyed as `T&`), REFUSES an unstamped node, the four builders stamp; re-authored on #1231 | done (Opus, 1 review) 6ac6b855 | comboA (its own keydbg trace at the `stderr` gap; `construct<path, string&>` filed apart over a pre-existing gap) | #1232 #1233 filed |
| #1394 | a call whose EVERY arity-matching candidate the ranker refused kept the ORDINARY-LOOKUP pin and RAN: `PickProbe` → a refusal RECORD at the pin site → `report_unviable_calls` drained after the CB-200 fixpoint's final round ("never", not "not yet"), TU-root-only, gated to provable refusals (a plain `X&` vs a builtin / a provably different canonical type — the un-gated verdict rejects 40 valid tests = live ranker gaps) | chain (Opus r1 = a 491-line validator, REJECTED by the orchestrator as a crutch; r2 REJECTED (fired in eagerly-instantiated never-called members); r3 ACCEPT) | landed c7091e4c (job 960) | #1409 #1410 #1411 filed |
| #1398 (A) | the ladder measures REACHABLE debt: a `[temp.inst]/3-dead` bucket in placeholder-census.sh + ladder-judge.py (a Placeholder in a copy member of a move-only instance clang never instantiates), read from a POSITIVE FACT — dump.cpp emits ` deleted` on a deleted special member — with two vetoes (a live copy-shaped member; an unmarked one); PLUS the judge's function-name parse fixed (`(\S+)` cut templated names at a space: 8051 functions collapsed into 3292 keys — the landing rule was LOOSER than believed) | chain (Opus r1 REJECTED, r2 REJECTED, r3 ACCEPT + Fable's F6 fold-in) | landed c7091e4c (job 960) | (B) lazy special members designed, not attempted |
| #1391 | copy-initialisation of a class from a GLVALUE of a different class through a converting ctor stored a raw ADDRESS (var-decl leg #649 gated on `Struct`); `InitCategory::Lvalue` | chain (Opus, 1 review) | landed c7091e4c (jobs 950 / 960) | #1401 #1402 filed |
| #1392 | [class.copy.assign]/2 through a member: `Class::implicit_copy_assign_deleted` from DECLARED members; r2: a by-value `operator=(X)` counts (`assign_param_is_self`) | chain (Opus r1 REJECTED, r2 ACCEPT) | landed c7091e4c (jobs 950 / 960) | #1403 #1406 #1407 filed |
| #1397 | a hoisted closure body looks names up in its enclosing BLOCK (`Scope::lambda_enclosing`, three guards); r2: `fold_constexpr_init`'s cast arm needs a type-naming callee (`twice(21)` folded to 21) | chain (Opus r1 REJECTED, r2 ACCEPT; Fable's paren/unary callee fold-in) | landed c7091e4c (jobs 950 / 960) | #1408 filed; cpplet's own `deleting_subobject` lambda −7 Placeholders |
| #1380 (half) | the RHS value category of `x = f(...)` through a function POINTER / a CommaExpr recovered from the lowered IR node ([expr.call]/1, [expr.comma]/1); the #1368 deleted-operator report stays PARKED (an overloaded prefix `++` is pinned by the resolver — #1405) | chain (Opus r1 REJECTED, r2 REJECTED, r3 ACCEPT) | landed c7091e4c (jobs 950 / 960) | #1405 filed; #1380 open for the re-arm |
| #1390 | a capture-less lambda in a function-template instance gets a per-instance closure when its SIGNATURE names a local class; `collect_classes` / `collect_functions` walk every FuncDef child (the synthesized closure ClassDecl hid the Block) | chain (Opus, 1 review) | landed c7091e4c (jobs 950 / 960) | #1404 filed |
| #1313 | canonical_name's `ArgAliasReduceFn` — an ENVIRONMENT callback so an alias-template argument reduces through the hook, `reduce_member_alias_for_key` relaxed | done (Opus, 1 review) 79a5cc7f 09-09 | night1: 324 → 254 = 254 + 0 (closures +3 = its own environment lambdas at the capture gap) | #1340 filed |
| C-5b (a) | `peel_alias_target`'s pin optional for a QualifiedName; `MemberAliasCycleReport` drained before GATE 2; an unpinned head is REFUSED (#1204 #1212 #1213) | done (Opus, 1 review) 4d7c248d | night1 | #1372 (point of declaration) filed |
| C4 residue | #992 `fn_template_pack_left_to_deduction` + `pack_in_deduced_context` ([temp.deduct.type]/5); #991 `eligible_alias` refuses an alias TEMPLATE | done (Opus + Fable r2 / Opus) 33e3467d / 797d70b8 | night1 | #1349 filed |
| C2 gap 3 | #1058 + #1315 closure capture-field types from the entity IN the instance (`synthesize_for_lambda`); #1296 closure param / return pins (`pin_local_type_names`) | done (Opus, 1 review each) 3594d894 / aa048f52 | night1 | #1343 #1344 #1345 #1390 filed |
| #1228 slow path | the `<expr>` fallback DELETED; `fold_substituted_default` | done (Opus, 1 review) ffe84749 | night1 | — |
| A9e | three more Contract data retired; `TruncatedLeaf` STOPPED, `FillGap` CLOSED — A9 is done as far as the registry's shape allows | done (Opus, 1 review) 303581f0 | night1, ladder-neutral | #1386 (the `LeafHeads` truncation) filed |
| C2 gap 2 | #1283 `infer_type`'s ADL probe gated on `!ordinary_found_any` | done (Opus, 1 review) 7530c0f3 | night1 | C2 (b)(c)(d) MEASURED and PARKED: a fourth gap family (`tuple_element<…>::type&` / `T&` parameters in an instance) traps the parser rung — measurement on #1283 |
| B hole 3 | #1339 the #960 `pick_same_class_assign` route DELETED (ownership.md step 9) | done (Opus, 1 review) bce84095 | night1 | — |
| B holes 1–2 | #1337 + #1338 implicitly-deleted special members (`deleting_subobject`, `Function::implicitly_deleted`, `refuse_deleted_assign`; std/utility pair `= default`); the conditional operator's `same_type` peels references | chain (Opus + Fable r2) | landed 7f247f20 (jobs 920 / 940) | #1384 (its own regression: deleted copy + discarded trivial move) → #1370 r2 |
| #1147 | closure special members deleted per [expr.prim.lambda.closure]/13; `New` 2/5 through `own_new_init`; the member-call arm reports a deleted pick; the three `New` ctor arms refuse a deleted pick | chain (Opus + Fable r3 + follow-up) | landed 7f247f20 (jobs 920 / 940) | — |
| #1350 / #1346 / #1347 | the speller: `&`/`&&` collapse on a peeled child; `Pos::ArgHead`; the key HEAD namespace-qualified + `$tuN::` (`spell_head_ns_prefix`) | chain (Opus, 1 review each) | landed 7f247f20 (jobs 920 / 940) | #1382 #1383 #1386 #1387 filed |
| C-5b (b) | `Contract::reduce` RETIRED (−44 LOC); the sibling reducer STOPPED (#1372) | chain (Opus, 1 review) | landed 7f247f20 (jobs 920 / 940) | — |
| #1341 / #1375 | a fold-time filler substitutes a dependent alias-template default; ONE `fill_default_arg` (src/semantics/default_args.h) | chain (Opus, 1 review each) | landed 7f247f20 (jobs 920 / 940) | — |
| #1368 | std/vector relocation by construction; the `vector<bool>` assign family; the operator report PARKED behind #1380 (job 910 refused two TUs on a mis-pinned deleted `operator=`) | chain (Opus, 2 rounds + Fable r3) | landed 7f247f20 (jobs 920 / 940) | #1376 #1377 #1378 #1379 #1380 filed |
| #1367 | a function-LOCAL class and a namespace class of the same name are two classes everywhere (`resolve_member_call` keeps the pinned Declaration; `qualify_class_names`) | chain (Opus, 1 review) bb9d79f9 | landed 7f247f20 (jobs 920 / 940) | #1389 #1390 filed |
| #1381 | `return m;` into a DIFFERENT class type and a prvalue `T(args…)` probe the converting ctor as an RVALUE — the `scopes` rung TRAP job 910 exposed on the chain (`try_match` into `optional<Match>`) | chain (Opus, 1 review) | landed 7f247f20 (job 920: the rung is the review, rc=42) | #1388 filed |
| #1370 + #1384 | a class with a DELETED implicit copy and no destructor is never stored by its bits (`own_into`'s `by_value_class` invariant: only `Declined` / `Refused`); a TRIVIAL member is KEPT beside a declared-deleted opposite (#1384 = #1337's chain regression); round 3: [class.copy.ctor]/10 and [class.copy.assign]/9 at the synthesis — a defaulted-deleted MOVE is DISCARDED (ignored by overload resolution), round 3b: the operator route re-selects the copy assignment (#1393) | chain (Opus r1 REJECTED, Opus r2 REJECTED, Fable r3 + r3b; 66 + probes = clang) | landed 7f247f20 (job 940) | #1392 filed; the review's mirror lesson: the ENCLOSING class of a member with a user-deleted move IS move-constructible through its copy |
| #1385 | ONE type under TWO spellings in `conversion_rank`'s identity checks (`vector<PI>` vs `vector<pair<int,int>>`): `same_canonical_type` through the registry-key speller; `is_concrete_referent` TemplateId arm — NOT the request de-duplication the issue theorised; a WIDENING of identity (sweep-gated) | chain (Opus, 1 review) | landed 7f247f20 (job 940) | #1394 #1395 #1396 filed; #1362 unblocked |
| #1306 + #1307 | the speller peels an ARG-position alias under every contract; `decltype(<lambda>)` in the engine | done (Fable, 1 review) 47ae4195 | comboG: 342 → 336 | #1312 #1313 filed |
| #1311 | [temp.arg]/3 in the resolver: a niladic call with a type head is a FunctionType | done (Opus, 1 review) 5fa99056 | comboG | #1245 reachable (pre-existing) |
| #1303 + #1164 | `decltype(nullptr)` terminator in `alias_target_type` | done (Opus, 1 review) 3273880a | comboG | #1314 filed |
| #1302 | member-template instance arms + DeclModifierList free-function arm walk bodies | done (Opus, 1 review) 89bb950b | comboG | #1315 filed |
| #1300 | three registration-order walkers on `bases_first_order`; vtable tie by owner ancestry | done (Opus, 2 rounds) 79c8265a | comboH: 336 → 322 | #1317 filed; std/atomic helper restored (comboI) |
| #1259 | injected-class-name in type positions (C2 gap 1) | done (Opus, 1 review) ba612358 | comboH | #1319 #1320 filed |
| #1245 | C5 base-slot right-type refusal | done (Opus + Fable r2b, 2 rounds) 2da974c6 | comboH | conversion fn at a base slot pinned as a gap |
| #1251 | NSDMI il per object; `at_global_scope` retired | done (Opus, 2 rounds) a8f294e3 | comboH | #1318 #1322 filed |
| #1290 + #1285 | ONE brace-list-at-parameter builder for the operator-call and aggregate-assign arms | done (Opus, 1 review) 7a23b4e3 | comboH | #1321 #1323 #1324 filed |
| #1321 | the parser folds a braced RHS after every assignment operator | done (Opus, 1 review) eb269463 | comboI: 322 → 324 (+2 = #1309's own) | #1330 filed |
| #1312 | `req.tu` in lower_type's alias chase (two TUs' same-named unnamed-ns aliases) | done (Opus, 1 review) bbcf35c3 | comboI | #1325 #1332 #1326 filed |
| #1309 | ctor-template pass 1 ranked by [over.ics.rank] (allowlist of non-const rvalues); the rescue's multi-viable re-pick | done (Opus + Fable r2–r5, 5 rounds) 092967a2 | comboI | #1333 #1336 #1327 filed |
| #1314 | `nullptr_t` has an IR type; the scorer reads its identity off the spelling | done (Opus, 1 review) 0f56c017 | comboI | #1331 filed |
| #1316 | a C-cast over a braced functional cast parses; ONE `paren_group_may_start_cast` | done (Opus, 1 review) 1da854d2 | comboI | #1328 #1329 #1335 filed |
| std/atomic | `__atomic_ref_arith` restored on #1300 | done (Fable) 9297f7e1 | comboI (full std) | — |
| C2a | per-request half-type census in `TypeArena` (`CPPLET_DBG_UNTYPED=1` row) | done (Fable) 84739f3c | gate-only (measurement) | #1283 filed: the C2 experiment's three type gaps + the loud-refusal plan |
| #877 | the three C stream objects at global scope + the lower_lambdas `opaque` veto narrowed to escaped scopes | done (Opus, 1 review) 61b279af | comboD: 610 → 424 with #1241p1 | — |
| #1241 part 1 | the speller's alias-peel arms reduce through the hook (a decoy `time_point<…, common_type_t<…>>` key) | done (Opus, 1 review) f7ccecd0 | comboD; 0 DRIFT on keys.in + 10 std corpora | #1287 #1288 #1289 filed; #1306 (a decltype-of-lambda alias key now drifts across contracts — recovered by the retry ladder) |
| #1278 | return / assignment / argument brace lists through the one ctor selector; `brace_list_is_ctor_selection` | done (Opus, 1 review) 4a532168 | comboE | #1285 #1286 #1290 #1291 filed |
| #1265 | the `T(args)` temporary route asks `select_init_ctor`; the #1128 leg shared by the two `new` routes; vector `emplace_back` forwards | done (Opus, 1 review) a1edbfd0 | comboE | #1297 filed |
| #1282 | local class + call-shaped declarator; pending C-cast defer for a typedef-name type (51 sites) | done (Opus, 1 review) 58f15ad4 | comboE | #1292 (landed) #1298 filed |
| #1280 | partial-spec matching + ordering over ONE completed list; CTAD guide result reduced | done (Opus, 2 rounds) a4052fae | comboE | #1293 #1294 #1295 #1296 #1299 filed |
| #1292 | a local class inside a member function keeps its ctor; both collection walks descend through statement bodies | done (Opus, 1 review) 42aad70c | comboF | #1302 filed |
| #1284 | std/atomic's circular FP `atomic_ref` specialisations restructured on `__atomic_ref_base` | done (Opus, 1 review) 3d64c2a4 | comboF | #1300 #1301 filed |
| #1246 map half | ONE consuming `_insert_at`, emplace / try_emplace / insert(pair&&) for map + multimap; the unordered_map deviation reverted | done (Opus, 1 review) 3376f3c7 | comboF | #1303 #1304 #1309 #1310 filed |
| #1279 + #1270 | the last three request builders on the global-qualifier helper | done (Opus, 1 review) 65bced2d | comboF | #1305 #1308 filed |
| #1243 | the `scopes` rung's MECHANISM 8: an NSDMI brace list runs [over.match.list] phase 1 through the namespace-scope selector | done (Opus, 1 review) dee8d8ac | comboA; scopes rung rc=42 | #1244 #1251 filed |
| #1228 | the fast-path `<expr>` fallback retired (loud refusal; CharLit / FloatLit taught); slow path keeps a head-qualified residue | done (Opus, 2 rounds) 393b7da1, OPEN for the slow path | comboA (three attributed refusals) | #1245 filed |
| #1235 / #1238 | the alias-typed receiver of a qualified call; a QualifiedName callee spells the whole path | done a0bc7d77 / 9cc80686 | 646 / 673 alone at b6ef6559 (0 gains / 4 attributed) | #1241 #1258 filed |
| #1241 part 2 | `param_type_at` read the FuncDef slot for ctors — no constructor was ever ranked | done (Opus, 2 rounds) aa8e4dfe | comboB | #1252 #1259 #1262 #1263 filed; parts 1 / 3 open |
| #1242 + #1253 | a leading `::` kept as `NodePayload::is_global_qualified`; ONE helper at every request builder | done (Opus, 2 rounds + 1) 26639e3f / beab20c4 | comboB / comboC | #1256 #1270 filed |
| #1239 | a member operator on a const receiver re-picked through `find_method` | done (Opus, 3 rounds) 0f240008 | comboB | #1254 #1255 #1257 #1260 #1261 filed |
| #1271 + #1244 | the aggregate leg refuses a class with constructors; NSDMI brace list / copy-init prvalue through the one selector | done (Opus, 1 review each) 7c66733a | comboC | #1267 #1268 #1272 #1278 filed |
| #1246 / #1269 / #1264 | std unordered_map forwards (map BLOCKED → the two blockers fixed) | done (Opus) 88f77f8f / e35747ad / 3c370737 | comboC | #1265 #1266 #1273 #1274 #1275 #1276 #1277 filed |
| #1209 | `RuleResult::consumed` RAW vs the rules' ALIVE counts: ONE `raw_span` helper, 7 sites (the audit's template_id_typed.cpp:818 is the non-latent one) | done (Opus, 1 review) bcaf116f — UNLADDERED | — | #1217 #1218 filed |
| #1205 | ONE [dcl.init.string] leg for 8 routes; the elision guards gated on the leg's predicate (round 2) | done (Opus, 2 rounds) b2c9d3f3 — UNLADDERED | — | #1216 #1219 filed |
| #1217 | a conversion operator to a template-id keeps its arguments: `operator-name` deferred while the target grows | done (Opus, 1 review) 4e00cbdf — UNLADDERED | — | #1220 #1221 #1223 filed |
| #1140 | the `scopes` rung's mechanism 6: `class_of_object_operand` (never through a Pointer) + `deref_result_type` (lvalue-to-rvalue first) | done (Opus, 1 review) cbc2435d — UNLADDERED, rung unmeasured | — | #1215 #1222 filed |
| `Alias::PeelNone` retired | the datum DELETED: `as_registered()` peels like every other contract; #405's reason died with C-1a/C-2 | done (Opus, 1 review round; rebased onto C-5 by a 3-way apply), ladder 815 = 779 + 36 | 09-05 | concrete −18, all removals (`make_move_iterator` ×4, `std::move` through container aliases ×14); 8 of 1940 captures moved, 0 exit codes; `[key-stat]` unmoved; filed #1197 #1198 |
| A9 | retire the A4 data (`Reach` first) | **4 of 9 retired** (`Reach`, `qualified_name_per_component`, `fill_strips_nested`, `DefaultsAt`), byte-identical, ladder-neutral; `FillGap` measured TWICE and STOPPED for real (owner allowed a laddered key-move step on 09-04; the full measurement with tests/std/algorithm in the corpus showed the fallback spells a `::std` head with its path where #1025/#989 file it BARE → two std tests regress; the CLASS-nested improvement it also brings is #1172's root fix instead) | fd63b69e 09-03; e7f5c41d 09-04 | `run/local/1049-a9-appendix.md`, `1049-a9b-appendix.md`, `1049-fillgap-appendix.md`; left: `Fallback`, `FillHead`, `TruncatedLeaf`, `strip_filled_set`; `FillGap` is KEPT for a reason (#1172 landed 09-04 and the retirement still regresses std/algorithm: the `::std` head takes `apply_fallback` → `base_of` and never reaches the truncation — spellers.md A9d) |
| A6 | IR class names fully qualified (#1037): the registry key through `spell_owner_class_prefix`; `Class::leaf` for the 18 source-text consumers; base mem-inits resolved by identity | done (Opus, 2 review rounds), ladder-neutral (852; one message spells `ir::Type`) | 74fac384 09-04 | `run/local/1037-appendix.md` (121-site table); 4 goldens re-blessed; left #1167 |
| C4 | dependent-key hygiene (#991 #992 #1066 #1067) | **DONE as the C-1a … C-5a chain + #1192 + #1201** (the assertion armed 09-06) | see the rows above | instance-aliases.md |
| C2 | stop minting half-types | **measured 09-08 (Fable): the arms-to-null experiment regresses 3 tests SILENTLY — see #1283; C2a census landed 84739f3c** | — | #1283: three type gaps (#1259 family, template-for `auto&`, #1058 family), then loud refusal at the four declaration routes, then the arms, then the arena asserts |
| D7 | alias-dedup reconciliation | **done in C-5** (`alias_decls_equivalent`, 55f4d255) | — | dups.md |
| C6 | census as a pre-`lower_to_ir` check | **open** | — | after C2–C5 |

Dependencies still in force: A9 before A6 (A6 moves keys; A9 must measure
against a fixed key set); C6 after C2–C5; C4 needs the ladder; B8's
`decline_unconstructible` flip needed #1127 — fixed 09-03, flipped 09-04.

## 4. Gates and measures — current baselines

- `./cpplet-test --suite tests/unit` — **2362/0/4 at c7091e4c** (09-10; 2321/0/4 at 7f247f20, 09-09 job 940; 2286/0/4 at bce84095 = batch 1; 2261/0/4 at 9297f7e1; 2210/0/4 at 65bced2d; 2191/0/4 at 7c66733a; 2166/0/4 at 393b7da1; 2143/0/4 at cbc2435d; 2134/0/4
  at 4e1df37e; 2048/0/5 at 6c189303; 2111/0/4 at e1f6092b). FULL std (`./cpplet-test --suite
  tests/std -j 3`, ~20 min locally) — **895/0/2 at c7091e4c** (09-10 jobs 950 / 960; 894/0/2 at 7f247f20, 09-09 job 940; 890/0/2 at bce84095, job 900; 889 at 9297f7e1; 871/0/2 at 4e1df37e (869 at
  609d2789; +1 = std/functional/function_named_param_type, 09-06) (skips: one pre-existing, plus
  `tests/std/vector/converting_elem_ownership.skip` = #1144). The full std
  caught what picked tests missed three times in the wave — it is not
  optional for a widening change.
- `tools/self-interp-sweep.sh` — **198/198** at every 08-30 landing (local,
  12–14 TIMEOUTs under Mac load, each re-run alone with
  `tools/self-interp-tu.sh`, rc=0). A TIMEOUT is not a clean TU.
- `tools/self-interp-ladder.sh` — **292 = 179 concrete + 113 dead at c7091e4c** (09-10 job 960: the `[temp.inst]/3-dead` bucket of #1398 (A) separates the never-called copy members of move-only instances from REACHABLE debt; job 950 before it 304 → 291 = 291 + 0 by function; the +1 of job 960 = #1394's own lambda) after **304 = 304 + 0 at 7f247f20** (09-09 job 940: 305 → 304 vs chain 24, one gain = #1385's own `same_canonical_type`; the chain's +51 over batch 1 = #1337's designed silent → loud conversion in never-called copy members of move-only instances at #1398's eager-instantiation gap, closures +7 = #1337's own lambda at #1397 — both rungs pass, none of it executes) after **254 = 254 + 0 at bce84095** (09-09 job 900, judged by function against 324 at 9297f7e1: 0 pre-existing non-lambda functions gaining; closures +3 = #1313's environment lambdas at the capture gap, own code) — the history: last good **788 / 67 636 / 503 at
  cb7efa8b** = **788 / 67 842 / 503 at 11ee7134** (2026-09-03, 2910 s, 39 GB resident; B4/B5/B7 ladder-neutral, census identical by reason+file) = 788 / 67 842 / 503 with #1127 + A9 (census identical) = **789 / 67 850 / 503 at 4df7cc34** (B8: the +1 is `stderr (no decl)` in lower_byval.cpp, the census's new `fprintf`, #877) = **795 / 68 041 / 509 at 609d2789** (#1128: +6 = two NEW loud reasons, `assignment RHS of unique_ptr<…>: no callable move constructor`, in the dead `pair(const T1&, const T2&)` bodies the removed refusal imaged silently) = **795 / 68 171 / 509 at e747a602** (#1149: histogram identical, +130 functions) = 795 / 68 198 / 509 at e7f5c41d (A9b: histogram identical; +27 functions = #1155's interpreter containers) = **851 / 68 200 / 564 at a77a9883** (the decline flip: +54 loud `initializer of unique_ptr<…>: no callable copy constructor` in the 3 dead `const T&` bodies of `std::vector` × 18 element types, +3 `call target unresolved` = the patch's own new lower_collect.cpp calls hitting the pre-existing gap, `<untyped>.push_back` −1) = 852 / 68 205 / 564 at 5a17608a (#1157: +1 = its own changed `pick_constructor_by_types` call) = **852 / 68 228 / 564 at 74fac384** (A6: histogram identical, one message spells `ir::Type`; +23 own functions) = **859 / 68 231 / 570 at 6c189303** (#1129: +6 = the dead `pair(const pair&)` bodies now loud as `no callable copy`, +1 own-code site) = 859 / 68 231 / 570 with #1172 (census identical: a key-spelling fix whose two moved captures are unit probes) = **861 / 68 241 / 571 with B8 (d)** (+1 `stderr (no decl)` = the census's new `fprintf`, +1 `call target unresolved: f (1 args: a_0)` = the patch's own `std::function<bool(ir::Class*)>` callback instantiating one more `__fn_invoker` body at the pre-existing std/functional gap, 9 → 10). = 859 / 68 231 / 570 with 1172b alone on the base (census identical to the #1172 ladder; the key-head owner walk in `materialize_one`) = 859 / 68 239 / 570 with #1150 alone on the base (census identical; +8 own functions = `contextual_convert`) = **866 = 797 concrete + 69 dependent / 68 328 / 573 with #1179** (the TWO-NUMBER BASELINE for the dependent-declarations steps, 09-05: +7 = the instrument's own code at pre-existing gaps — its `fprintf`, two `std::function` callbacks at the `f (1 args)` gap, an untyped `pair`, `.key_is_dependent` through an untyped pointer, one `method not found`; +89 own functions; whole-program, dependent-key bodies are 8 % of the ladder, not the ~93 % assumed — the debt is the 797) = **840 = 801 + 39 / 68 194 / 547 with C-1a** (dependent −30, 134 decoy functions gone, no NEW reason text; concrete +4 = the `reverse_iterator<iterator|const_iterator>` decoys now requested from INSTANCES under alias-NAME keys — `Alias::PeelNone`, #405, whose retirement C-3 measured — no longer classified dependent by the stamp's peel mode (the patch adds no print — the `stderr` sites are line shifts); 27 Placeholder sites removed) = **828 = 792 + 36 / 68 152 / 536 with C-2** (concrete −9, dependent −3, 42 decoy functions gone, no function gains, only `comp` / compound-assign / `subscript current` counts fell) = **829 = 793 + 36 / 68 301 / 536 with C-1b + C-3b** (one job; +1 concrete = C-3b's own `fold_template_arg_constants(*inst->tree)` call at that function's pre-existing gap, +149 own/real functions) = **830 = 794 + 36 / 68 316 / 537 with C-3** (+1 concrete = the patch's own `std::function` callback at the `f (1 args)` gap, +15 own functions) = **833 = 797 + 36 / 68 504 / 539 with C-5** (night 2; +3 concrete = the patch's own `kAliasDepthExceeded` constant and `[alias-depth]` print at pre-existing gaps, +188 own functions) = 833 = 797 + 36 / 68 638 / 539 with #1184 (identical; +134 own functions) = **815 = 779 + 36 / 68 531 / 525 with `Alias::PeelNone` retired** (concrete −18, all removals: `make_move_iterator` ×4 and `std::move` through container aliases ×14 now resolve) = **822 = 786 + 36 / 68 457 / 527 with C-4** (vs C-5 on the same base: concrete −11, 47 decoy functions gone, +3 own `stderr` prints; `[key-stat]` 372 → 368) = **760 = 724 + 36 / 68 456 / 475 at f3379b91** (#1192 round 2, 09-06: concrete −62, the per-function judge 0 non-lambda gains; round 1 had read 770 = 734 + 36 with TEN real gains in src/preprocessor hidden inside the falling total — the lesson of the night) = **720 = 720 + 0 / 68 340 / 451 with #1201 on f3379b91** (`dependent` 0 by construction; concrete −4; 116 decoy functions gone) = 760 = 724 + 36 with #1191 on f3379b91 (neutral; the closures +2 = its own new lambda at the capture-typing gap) = 765 = 729 + 36 / 68 628 with C-5a on f3379b91 (+5 = own code at pre-existing gaps: a `stderr` trace, `<untyped>.st` ×3 in the callback lambda, one `deque<unique_ptr<Node>>` element initialiser #1214; +172 functions = instances reached under their peeled keys) = **725 = 725 concrete + 0 dependent / 68 507 functions / 453 with Placeholders** (the per-function judge vs the #1192 ladder: the only two non-lambda gains are C-5a's own — the guard ctor's `stderr` trace and the `deque<unique_ptr<Node>>` initialiser #1214; closures 237 → 238, own lambdas; every pre-existing function at or below its count) at 4e1df37e (the four together; vs 822 = 786 + 36 at e1f6092b: concrete −61, dependent −36 by construction). = **727 = 727 + 0 / 68 660 / 454 at 42220136** (the 09-06 measurement: the four day-run landings judged clean; +2 = the cleanup's exposure of #1235) The last laddered head is 7c986fc8's job: 728 = 728 + 0. #1231 (reviewed ACCEPT-WITH-NOTES) was REJECTED by its ladder — 716 = 716 + 0 but six Preprocessor functions gain `method not found` at every `synthetic_lexeme_storage_.emplace_back(…)` — and its server job advanced the `scopes` rung PAST mechanism 7 to teardown (mechanism 8: `~SymbolTable` → `~vector<const Declaration*>` `FieldAccess parent is not a struct value`).. Watch reasons:
  `(Reference ?).begin/.end` (51, #1066), `compound-assign` (25, #991),
  `method not found` (23), `<untyped>.push_back` (19), `p_` (18, #990),
  `stderr` (167, #877 — grows with every new `fprintf(stderr…)` in src/).
  A rise in an EXISTING reason is a hold; a rise only in the loud reasons
  (`argument has no type`, `no callable copy`) is the intended
  silent→loud conversion.
- Rungs: p1–p7 = 42; `parser` = **42** at 1fedd245, d361c58a, 3b131f4a
  (local, ~530 s); `scopes` = **42 since dee8d8ac (09-07, mechanism 8 = #1243)**, 42 at bce84095 (job 900), 7f247f20 (job 940) and c7091e4c (jobs 950 / 960); it TRAPPED on the 09-09 chain at `try_match`'s `return m;` into `optional<Match>` — a regression of #1337's deleted-copy detection exposing #1381, caught by job 910 and fixed on the chain — so a rung run is part of every chain gate (was rc=1 at mechanism 6, #1140, from cb7efa8b through B4/B5/B7, ~745 s) — must not regress to an earlier
  mechanism. Give each concurrent rung its own outdir.
- `CPPLET_DBG_OWNERSHIP=1` over the 114-file corpus
  (`bash run/local/1050-census.sh <bin> <out> run/local/b4/corpus.txt`,
  last `run/local/b4/census-b7.txt`): `Call`/`VirtualCall`/`Construct`/
  `New`/`AggregateElement`/`NewInit`/`Discarded` bad = 0 (`Discarded` since #1173, 09-05); `ReturnValue bad 2` since B8 (d) (was 6: the `return {…}` aggregate now goes through the funnel; the 2 = `return block;` of a `unique_ptr` named in an if-condition, lower_stmt.cpp);
  `VarDeclInit bad 5` since the B8 remainder (was 206 at e747a602: the
  dropped 201 are the `vector` `const T&` bodies, now loud; `checked` is
  nondeterministic ±1 run to run — not a signal);
  `AssignRhs bad 216` with `exempt memberwise-ctor seed = 1269`
  since B8 (was 1487/1489 with the seed counted); `MaterializeInit bad 4` since B8 (d) (was 7; the 4 = cps_interp.cpp `Value::payload` variant temps) with `exempt dtor-only bitwise copy (ownership.md D5, by design) = 1`; `ThrowObject checked=3607 bad=0 funnel-issued=3607` since #1149. `CPPLET_DBG_UNTYPED=1` exempt/non-exempt totals
  byte-identical since C5. `[key-stat]` **280 instances / 280 keys** (09-08 at 65bced2d and unchanged through bce84095, 7f247f20 and c7091e4c; 288/288 on 09-06 at 4e1df37e; 368/367 at
  e1f6092b, 404 on 09-04, 449 on 08-28) on
  `run/local/consolidation/spellers-probes/keys.in`; ONE `vector<…>` key on
  `run/local/1024-key3.cpp`.
- Goldens: 57 dump goldens contain a `<`; A6 will move some — bless per
  step and read every diff (house rule).

## 5. Size — projected vs actual

Projected: A ≈ 37–41 agent-hours net −900 LOC; B ≈ 38–54; C ≈ 46; D ≈ 6–8;
≈ 130–150 in total. Actual through 08-30: three night runs + three day runs
for 22 steps. A's LOC is a WASH (A4's disagreements were paid for as engine
legs + documentation; the −900 never materialised — A9's deletions are
where it would come from); B is strongly net negative (B4 −338 lines of
table, B5 −140, B7 five mechanisms → one). Every step's review found at
least one real gap the suites and the census could not see (derived-
through-reference images, the `KVarBind` re-bind that crashed the `parser`
rung, `~E` on unbuilt `__il_arr` cells), so "review + rungs" — not the
suites — is the gate that made the wave safe.
