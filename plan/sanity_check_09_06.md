# Sanity check 2026-06-09 — non-determinism в компиляторе (CB-215)

Сводка по investigation'у недетерминированного бага CB-215 и общая
классификация источников non-determinism в компиляторе. Основная
гипотеза для CB-215: **OOB / uninit read где обычно значение 0, но
occasionally non-zero**.

---

## CB-215 — что воспроизводится

**Repro** ([`/tmp/cb215_repro.cpp`](../tmp/cb215_repro.cpp)):
```cpp
#include <utility>
int main() {
  { std::pair<int,int> p{10,20}; int total=0;
    template for (auto x : p) { total += x; } if (total!=30) return 1; }
  { std::pair<int,int> p{100,200}; int total=0;
    template for (int x : p) { total += x; } if (total!=300) return 2; }
  return 0;
}
```

Каждый `cpplet --execute` — отдельный процесс. Failure rate стабильно
**0.3–0.6%** (5–20 из 3000 runs). Single-block версия — 0/2000 fail.
Нужны ≥2 блока `template for` над одним tuple-like типом.

---

## Конкретные эффекты

1. **Видимая ошибка:** `cpplet: cps-interp: expression kind not yet
   supported: Placeholder` (exit=1).

2. **Источник Placeholder'а — два разных места** в IR на failing runs:
   - [`src/ir/lower_call.cpp:1146`](../src/ir/lower_call.cpp#L1146) —
     `"call target unresolved"` для `get<I>(__range)` callee
   - [`src/ir/lower_expr.cpp:1697`](../src/ir/lower_expr.cpp#L1697) —
     `"ambiguous or unresolved name"` для variable references (`x`,
     `__tfor_range_K`)

   Какое именно срабатывает — варьируется по run'ам. Обе manifest'ации
   указывают на одно: AST-нода с известным `resolved_decl` или fresh
   callee, который **не прошёл через resolve_overloads**.

3. **Locality:** Failure всегда на **втором** `template for` блоке.

---

## Что НЕ является root cause (исключено пробами)

- ❌ **ASan silent** на 1000+ runs (UAF/OOB исключены). С
  `detect_container_overflow=0` тоже чисто.
- ❌ **Не materialize_one prune** — `inst->pruned=false` для всех
  `get<...>` instances в failing runs.
- ❌ **Не pick_best survivors empty** — на failing runs survivors=4
  включая rank=0 candidate.
- ❌ **Не materialise_pick null** — возвращает non-null `picked` через
  cache hit path (`existing->decl` всегда non-null).
- ❌ **Не iter VarDecl missed** — все 4 lower_var_decl calls для `x`
  срабатывают, `var_map_[d] = v_ptr` корректно ставится с
  `d->ast_node == &n` match.
- ❌ **Не Phase 4 (CB-212) mapping reduction** — выключение этого кода
  не влияет на rate.
- ❌ **Не constraint_expr UAF (CB-213-style)** —
  `rebind_constraint_exprs` отрабатывает.

---

## Главное открытие: AST-shadow

В failing run на одной source location существуют **две CallExpr
Node'ы** для `get<i>(__range)`. Подтверждено probe'ами:

**Successful run trace (passing):**
```
post-mat picked=0x135e40b70 callee=0x147184f10 loc=4:31   (block 1 iter 1)
post-mat picked=0x135e48c20 callee=0x1471f7fa0 loc=4:31   (block 1 iter 2)
post-mat picked=0x135e48c20 callee=0x146c92060 loc=6:30   (block 2 iter 1)
post-mat picked=0x135e48c20 callee=0x14717ee20 loc=6:30   (block 2 iter 2) ← существует
```

**Failing run trace:**
```
post-mat picked=0x135e40b70 callee=0x147184f10 loc=4:31
post-mat picked=0x135e48c20 callee=0x1471f7fa0 loc=4:31
post-mat picked=0x135e48c20 callee=0x146c92060 loc=6:30
                                                ↑ block 2 iter 2 МИССИНГ из resolve_callee
...
PLACEHOLDER call target unresolved callee=0x14717ee20 loc=6:30 resolved=0x0
```

`resolve_callee` обрабатывает **3 из 4** callee'ев. IR lowering затем
видит **4-й** (тот самый `0x14717ee20`), у которого `resolved_decl=null`.
**`resolve_callee` и `lower_call` смотрят на разные ноды.**

---

## Общая таксономия non-determinism в компиляторе

### 1. Hash randomization (std::unordered_*)

Iteration order зависит от hash seed (per-process random в libc++ под
некоторыми флагами, иначе address-of buckets). Влияет, когда код
**итерируется и принимает решение на основе порядка**.

В cpplet `default_filled_tids()`, `templates`, `var_map_`,
`class_ast_to_ir_` — везде unordered_map. Но **лукапы** детерминистичны.
Только iteration order варьируется.

### 2. Pointer values как ключи решений

Если код сравнивает указатели (`<`, `>`), сортирует по адресу, или
вызывает hash от указателя — результат меняется каждый run. Подвид #1.

### 3. Static initialization order между TU

Не наш случай — single binary, одна `main`.

### 4. Uninitialized memory reads ← основная гипотеза

Чтение из памяти, не записанной на этом code path. Виды:
- **Stack uninit:** локальная переменная без initializer'а, `int x;`
  без присваивания, читается до записи.
- **Heap uninit:** `new T` (NOT `new T()`) без user-defined ctor — POD
  fields = garbage. `std::make_unique<T>()` делает `T()` (value-init),
  поэтому safe — НО только для `T` с user-defined ctor или для
  скаляров (zero-init).
- **Reused heap:** `delete` + `new` той же арены может вернуть тот же
  block с прежними данными.
- **Padding:** `memcpy` структуры с padding bytes — padding может быть
  garbage.

### 5. Out-of-bounds reads / pointer arithmetic ← вариант гипотезы

- `vec[i]` где `i >= vec.size()` но в пределах `capacity()` (без
  UB-warn, ASan может пропустить с `detect_container_overflow=0`).
- `vec[i]` отрицательный или огромный — обычно SEGV, но если рядом
  валидная аллокация — тихое чтение.
- `string_view::data() + offset` за пределы.

### 6. Use-after-free с reuse

ASan ловит обычно. CB-213 был классический. CB-215 — ASan silent →
НЕ это.

---

## Гипотеза «обычно 0, иногда нет» применительно к CB-215

Это **сильная** гипотеза для CB-215 потому что:

| Свойство CB-215 | Соответствие OOB-обычно-0 |
|---|---|
| Address-value-dependent | ✓ — что лежит в незаконно прочитанном месте зависит от layout |
| ASan silent | ✓ если OOB в зоне allocated-but-unused (heap arena padding, vector capacity-size gap, struct padding) |
| 0.3-0.6% rate | ✓ соответствует low-probability hit'у non-zero бита в обычно-zeroed regionе |
| Под ASan ВООБЩЕ не воспроизводится (80/80 по доку) | ✓ — ASan allocator: pages с red zones между объектами + initialized в pattern, layout сильно отличается |
| Симптом «два callee в одной локации» | ✓ — если bool/int field "нужно ли копировать" обычно 0 (нет), но иногда non-zero (да, копируй) → создаётся shadow |

---

## Конкретные кандидаты в cpplet codebase

### A. `Node::is_*` bool flags

Node имеет много bool полей (`is_dependent`, `is_pack`,
`is_default_filled_arg`, `is_noexcept`, `is_final`, и т.д.). Если Node
создаётся через нечто отличное от `std::make_unique<Node>()` —
например, copy/move из moved-from state — bool'ы могут быть garbage.

Особенно подозрительно: **`is_default_filled_arg`** — установление этого
флага в substitute контролирует, копируется ли субдерево по другому
path'у.

### B. `Node::int_value` / `keyword_id` / `punct_id`

Если читается как `if (n.int_value == K)`, а Node — fresh-allocated
default — должен быть 0. Если pool reuse'нулся — может быть garbage.

### C. Buffer pool / arena allocator

`SymbolTable::synth_nodes_` — vector<NodePtr> с move'ами. Если что-то
держит `Node*` в этот pool и pool reallocate'ится (vector capacity
grow), pointers становятся... wait, NodePtr — unique_ptr, address Node
объекта стабилен (на heap). Vector хранит unique_ptr'ы. Сам Node на
heap не двигается.

### D. `std::vector` past size()

`children` vector в Node. Если код делает `if (children[2])` без
проверки `children.size() >= 3`, UB. На большинстве runs может попасть
в zero-pad capacity area; иногда — в reallocated past data.

### E. Конкретно для CB-215

В `scan_for_requests` или `instantiate_all`'s queue loop:
- Если проверяется `n.children[k]` без bounds check, и occasional run
  hit'ает stale capacity slot с non-null pointer — создаёт duplicate
  request.

Или в `mark_dependent_names` / `mark_dependent_names_with_instances`:
если walker'ит дерево и occasionally заходит дважды в один Node (через
uninit recursion guard), substitute может его deep-copy'ить дважды.

---

## Конкретные probes для проверки OOB-hypothesis

### Probe 1: UBSan
```bash
CXXFLAGS="-fsanitize=undefined -fno-sanitize-recover=all" make
```
Ловит signed integer overflow, OOB shift, null pointer deref, uninit
reads (с `-fsanitize=memory`).

**MSan лучше для uninit чем ASan** — но требует чтобы вся std была
compile'нута с MSan. Если есть MSan-built libc++ — это самый прямой
тест.

### Probe 2: Valgrind
```bash
valgrind --track-origins=yes ./cpplet --execute -I std /tmp/cb215_repro.cpp
```
Ловит uninit reads точно и показывает где значение было выделено но не
инициализировано. **Гарантированно поймает гипотезу** если она верна.

### Probe 3: `-ftrivial-auto-var-init=pattern`
По doc'у уже пробовали и flake остался. Это исключает **stack uninit**
конкретно. Heap uninit и OOB остаются.

### Probe 4: Heap zeroing
Glibc `MALLOC_PERTURB_=A` (или scudo's options) — заполняет malloc'нутые
блоки байтом. Если flake **исчезает** при non-zero pattern AND
появляется при zero-pattern → user prав, OOB-обычно-0.

### Probe 5: Specific OOB hunt
Заinstrument'ировать `Node::children` operator[] чтобы abort'ить при OOB:
```cpp
auto& operator[](size_t i) {
    if (i >= size()) std::abort();
    return data()[i];
}
```
Запустить 5000 runs. Любой abort = OOB найден.

---

## Оценка гипотезы

**Highly plausible (70%+).** Особенно потому что:

1. Все известные не-OOB источники non-det (UAF, hash order, pointer
   compare) исключены пробами.
2. Симптом "shadow tree" идеально вяжется с "occasional non-zero bool
   flag triggers an extra copy/visit".
3. ASan silent + `detect_container_overflow=0` silent — это narrow
   band где OOB-в-allocated-memory живёт.
4. Под ASan flake disappears (per doc, 80/80) — layout-driven, не
   logical.

---

## План для следующей сессии

1. **Valgrind на 100 runs** — most direct test гипотезы. Если найдёт
   uninit, локализует мгновенно.
2. Если valgrind silent — instrument'ировать
   `Node::children::operator[]` с bounds check и логом.
3. Также instrument'ировать ключевые bool/int reads в
   `scan_for_requests` и substitute с probe «значение != 0 → log».
4. Bisect compiler chain (см. plan/std/open-blockers.md CB-215 entry) —
   но добавив probes до/после каждого pass'а на конкретный target Node
   (find CallExpr at loc 6:30 с text "get") и логировать его bool flags
   + children.size() + resolved_decl.

Если гипотеза верна — будет конкретная строка в исходниках типа
`if (n.is_default_filled_arg)` или `n.children[3]->...` где не должно
было читаться.

---

## Выполнено 2026-06-09: Probe 1 (UBSan) + Probe 2 (Valgrind)

### Probe 1: UBSan на macOS — **NEGATIVE**

`-fsanitize=undefined,bounds,local-bounds -fno-sanitize-recover=all`,
10000 runs of `cb215_repro.cpp`:
- Flake rate: **18/10000 (0.18%)**
- **0 UBSan diagnostics** на 18 failures

Исключает классические UB категории (signed overflow, shift OOB, null
deref, alignment, static bounds, vptr). `-fsanitize=integer` нашёл
libc++ hash internal UB (unsigned shift) — это noise, не наш bug.

### Probe 2: Valgrind через Docker (Linux/amd64) — **NOT REPRODUCIBLE**

Setup: Ubuntu 24.04 + clang-18 + valgrind-3.22 в Docker.

| Build | Runs | Flake |
|---|---|---|
| Linux + clang + libstdc++ (glibc) | 3000 | **0** |
| Linux + clang + libc++ (glibc) | 3000 | **0** |
| Linux + glibc + `MALLOC_PERTURB_=0xAA` | 2000 | **0** |
| Linux + glibc + `MALLOC_PERTURB_=0xFF` | 2000 | **0** |
| Linux + amplified repro (5 blocks) | 5000 | **0** |
| Linux + actual `template_for_tuple.in` | 2000 | **0** |
| Valgrind memcheck `--track-origins=yes` | 1 (slow) | **0 errors** |

**macOS arm64 + libc++ + Apple's libmalloc:** 0.3–0.6% flake
(стабильно воспроизводится).

### Что это значит

**Bug — НЕ UB.** Все три mainstream sanitizer (ASan, UBSan, Valgrind)
молчат. `MALLOC_PERTURB_=0xAA` (заполняет fresh allocations
non-zero pattern — самый прямой тест "OOB-обычно-0" гипотезы) тоже не
воспроизводит.

**Bug — address-pattern-specific.** Apple's libmalloc даёт specific
allocation patterns (segregated tiny/small pools, aggressive slot
reuse), которые triggering control-flow divergence. Linux glibc
ptmalloc / libc++'s default allocator не воспроизводят.

**Это значит:**
1. ❌ Гипотеза "OOB / uninit read" опровергнута. MALLOC_PERTURB бы
   немедленно exposed это.
2. ✅ Bug — **legal control-flow non-determinism** на pointer
   hashing/comparison. Где-то в codebase'е есть код, который принимает
   решения на основе:
   - `unordered_*` iteration order над `const Node*` keys (hash of
     pointer values)
   - Pointer comparison (`<`, `>`) между different allocations
   - Address-keyed work prioritization
3. Bug **technically не UB** — это deterministic функция от pointer
   values, которая даёт different result depending on allocator
   patterns. Стандарт это разрешает.

### Главные suspects (по grep'у через codebase)

**File-scope static `default_filled_tids()`** в
[`src/semantics/instantiate.cpp:249`](../src/semantics/instantiate.cpp#L249) —
`unordered_set<const Node*>` накапливает Node* указатели через всю
компиляцию. Lifetime указателей в set'е НЕ совпадает с lifetime
содержащих Node'ов (CB-212 это частично адресовал, но не полностью).

При aggressive address reuse Apple's allocator'а:
- Старый Node* становится dangling в set'е
- Новый Node по тому же адресу получает false positive в `count()`
- `is_default_filled(template_id)` returns TRUE для fresh template_id →
  skipping legitimate default-fill mutation на line 546
- ИЛИ через `template_arg_is_default_filled` в
  [`lower_type.cpp:2144`](../src/ir/lower_type.cpp#L2144)
  меняет canonical spelling → mismatched registry lookup

**Other suspects:**
- `SymbolTable::scope_for` map (`unordered_map<const Node*, Scope*>`) —
  pointer keys
- `template_ast_to_primary_` map — pointer keys
- `class_ast_to_ir_`, `fn_ast_to_ir_` в lowerer'е — pointer keys

Все они: pointer hash → iteration order varies → ok. Но если код
ИТЕРИРУЕТ и принимает решения на основе порядка — варьируется.

### Probe 3 (выполнено 2026-06-09): **CB-215 FIXED** ✅

Первая попытка — отключить `default_filled_tids()` set полностью
(всегда возвращать `false`) — **не помогла** (6/3000, vs baseline
0.3-0.6%). Hypothesis опровергнута: stale pointers в этом конкретном
set'е не были источником.

Вторая попытка — distributed counter probe в compiler.cpp по passes —
показала что **3/4 get-callees resolved**, ONE never visited
walk()'ом в resolve_overloads, ИЛИ все 4 resolved но NameRef
`__tfor_range_2` становится Placeholder.

Третья попытка — tree dump probe — нашёл что **VarDecl
`__tfor_range_2`** имеет non-null `st.scope_for(&n)` — указывающий
на scope, в котором Decl НЕ зарегистрирован. То есть:

**Root cause (ПОДТВЕРЖДЕНО):** stale entries в
`SymbolTable::node_to_scope_` (`std::unordered_map<const Node*, Scope*>`).
Apple's libmalloc агрессивно переиспользует свежеосвобождённые
адреса. Newly-allocated Node (VarDecl `__tfor_range_2` в
[`expand_template_for.cpp`](../src/semantics/expand_template_for.cpp))
может получить address X, у которого УЖЕ есть entry в
`node_to_scope_` от давно freed Node (бывшего Block с
bind_node_scope binding).

**Симптомная цепочка:**
1. `expand_template_for_tuple_like` создаёт VarDecl Node.
2. Apple's libmalloc возвращает address X, где X имеет stale
   `node_to_scope_` entry → Scope* S (ОТ ЧУЖОГО bind'а).
3. `lower_stmt(VarDecl)` вызывает `scope_for(&n)` → возвращает stale S
   (не nullptr!) → `current_scope_ = S` (НЕПРАВИЛЬНЫЙ scope).
4. `lower_var_decl` делает `current_scope_->find_direct(name)` →
   nullptr (имя зарегистрировано в outer_scope, не в S).
5. `var_map_[d] = v_ptr` НЕ выполняется.
6. NameRef в use site разрешается на правильный Decl, но `var_map_`
   miss → Placeholder.
7. cps-interp паникует "expression kind not yet supported: Placeholder".

**Fix** (34 lines):
- [src/semantics/symbol_table.h](../src/semantics/symbol_table.h) /
  .cpp: добавил `unbind_node_scope(const Node*)` метод.
- [src/semantics/expand_template_for.cpp](../src/semantics/expand_template_for.cpp):
  после построения всего outer Block subtree, scrub stale
  `node_to_scope_` entries рекурсивным walk'ом — для каждого Node,
  кроме intentionally-bound (outer Block + iter Blocks), вызвать
  unbind_node_scope.

**Verification:**
- `cb215_repro.cpp`: **0/5000** (baseline 0.3-0.6%)
- `tests/unit/tree_interp/template_for_tuple.in`: **0/2000**
- Full test suite: **751 std + 986 unit, 0 failed**

**Generalisable concern:** этот bug pattern может затрагивать ДРУГИЕ
passes, которые создают новые Node'ы и затем вызывают `lower_stmt`
на них без scrubbing. Любой call site с `bind_node_scope` уязвим.
Рекомендуется audit:
- `synth_nodes_` (если кто-то делает `bind_node_scope` на synth)
- `instantiate.cpp`'s instance trees (хотя deep_copy уже работает по
  значению, новые Nodes имеют address reuse risk)
- `desugar_*` passes
- `evaluate_if_constexpr` (rewrites in place)

### Long-term hardening 2026-06-10 — NodeKey composite key

После targeted fix (a228a01) сделана общая защита от address reuse в
**ВСЕХ** долгоживущих pointer-keyed Node-containers'ах:

**Изменения:**
1. **`Node::serial`** — monotonic uint64 ID, assigned at construction
   через `node_next_serial()`. Не propagated через `deep_copy` (новый
   Node получает свой serial).
2. **`NodeKey {ptr, serial}`** + `NodeKeyHash` в
   [`src/parser/ast.h`](../src/parser/ast.h) — composite key.
   `find(NodeKey{p})` миссит stale entry от freed Node по тому же
   адресу, потому что у нового Node свой serial.
3. **`NodeKeyMap<T>`** / **`NodeKeySet`** typedefs — удобные shortcuts.
4. **Migration** всех долгоживущих pointer-keyed containers:
   - `SymbolTable::node_to_scope_` ✓
   - `SymbolTable::template_ast_to_primary_` ✓
   - `default_filled_tids()` static set ✓
   - `Lowerer::fn_ast_to_ir_`, `class_ast_to_ir_`, `param_decl_map_`,
     `callsite_target_`, `lower_type_cache_eligible_`,
     `deleted_call_reported_`, `returns_to_temp_reported_` ✓

**Function-local `seen` sets** в adl.cpp / overload.cpp /
eval_int_constexpr НЕ мигрированы — их lifetime в пределах одного
recursive walk'а, никаких AST mutations внутри.

**Result:** targeted scrub_scopes() в expand_template_for убран
(больше не нужен — composite key защищает автоматически).

**Verification:**
- `cb215_repro.cpp`: **0/10000** (vs baseline 0.3-0.6%)
- `template_for_tuple.in`: **0/2000**
- Full test suite: **751 std + 986 unit, 0 failed**

**Coverage:** этот fix защищает не только template_for path, но и
**весь** codebase от address-reuse-induced false-positive lookups в
Node-keyed maps. Future passes, создающие новые Node'ы, не нуждаются
в explicit scrubbing.

**Net diff:** +153/-104 in 15 files. Largest contribution — typedef в
`src/parser/ast.h` (+55) и bulk migration use sites через script.

### Probe 4 (исследование scope)

Linux's glibc + libc++ build (без MALLOC_PERTURB) тоже clean.
Это **исключает libc++** как корень. Это **именно Apple's libmalloc**.
Значит pattern, на который реагирует bug, — характерная для Apple's
allocator distribution адресов.

Apple's libmalloc:
- TinyAllocator: 16-byte slots, aggressive intra-magazine reuse
- SmallAllocator: 512-byte slots
- Slots within a magazine adjacent, predictable spacing

Для Linux: ptmalloc2 даёт более randomized addresses, slots from
different mmap'd arenas, less collision.

Это **сильно поддерживает гипотезу stale pointer в set'е**: Apple's
allocator reuse'ит свежеосвобождённые slots гораздо быстрее → выше
chance что новый Node займёт address уже existing в `default_filled_tids()`.

---

## Кандидаты на spot deep_copy (из предыдущего investigation)

В порядке вероятности:

1. **`instantiate_all`'s scan_for_requests + queue loop** — walks
   `entry->tree` для каждого materialized instance.
2. **`mark_dependent_names_with_instances`** в
   [`compiler.cpp:1329`](../src/compiler.cpp#L1329) — pass walks instance
   bodies; может перезаписывать `resolved_decl`.
3. **`synthesize_pack_capture_closures`** — может заменять субдеревья.
4. **`evaluate_if_constexpr`** — переписывает trivially-true ветки
   `if constexpr` in place.
5. **`expand_template_for_tuple_like` второй вызов** — line 931 в
   compiler.cpp (run mode). Если каким-то путём вызывается дважды и
   второй раз находит residual TFor.
