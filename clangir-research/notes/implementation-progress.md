# CIR ThinLTO-подобный pipeline: журнал реализации

Дата: 2026-12-12. База: `llvm-project` с ClangIR 24.0.0git, локальная сборка
`/home/medicalwealth/llvm-project/build`. Экспериментальная обвязка:
`/home/medicalwealth/llvm-project/experiments/cir-lto`.

Документ фиксирует, что реализовано по этапам, какие метрики получены, какие
тесты проходят и что осталось за рамками.

---

## 0. Исходная точка (Phase 0)

До этапов 1–3 в дереве уже были:

- `cir-bottleneck-report` — per-function JSON с узкими местами
  (`analysis_limit`, `points_to_unknown`, `unresolved_indirect_call`,
  `external_calls`, `large_function`) и попыткой разрешить цели косвенных
  вызовов через типизированные function-pointer таблицы;
- `cir-emit-summary` — per-TU JSON `cir-summary` v1: функции/сигнатуры,
  глобалы/инициализаторы, type table, record layouts, direct/indirect call
  graph;
- `cir-lto-index` — общий symbol table и call graph, разрешение
  межмодульных indirect calls, per-module план (`inline_candidates`,
  `resolved/unresolved_*`);
- lit-тесты на эти инструменты и дизайн-заметки
  `cir-summary-schema.md`, `cir-lto-index-schema.md`,
  `cir-thinlto-design.md`.

Ограничения Phase 0: индекс только **описывал** решения, не применял их;
`resolved` означало «нашли хотя бы эти цели», а не «других целей нет»;
CIR не импортировался между TU; не было runtime-проверки семантики; linkage
модель была упрощённой.

---

## 1. Этап 1 — soundness, применение индекса и исполняемый корпус

### 1.1 Summary v2

Файл: `clang/lib/CIR/Dialect/Analysis/CIREmitSummary.cpp`.

Добавлено:

- `call_id` — стабильный номер indirect call внутри функции;
- `targets_complete` — структурная полнота target set: все
  function-pointer-слоты инициализатора известны;
- `targets_exact` — полнота + локальная неизменяемость;
- для глобалов: `written`, `escaped`, `function_targets_exact`;
- `type` — каноническое написание сигнатуры для materialize объявлений;
- type-aware разбор инициализаторов (`const_array`, `const_record`,
  `const_vector`, `zero`): null/указатель на не-функцию больше не считаются
  точными;
- анализ uses глобалов: запись через адрес, escape адреса в вызов/память.

### 1.2 Индекс: exactness и сигнатуры

Файл: `clang/tools/cir-lto-index/cir-lto-index.cpp`.

- Индекс агрегирует `written`/`escaped` по всем TU и повышает
  `targets_exact` только если таблица структурно полна, нигде не пишется и
  её адрес не утекает.
- В план добавлены `targets_exact`, `call_id`, сигнатуры и linkage целей.

### 1.3 `cir-apply-index`

Файл: `clang/lib/CIR/Dialect/Transforms/CIRApplyIndex.cpp`.

- один target → прямой `cir.call`;
- несколько targets → цепочка `cir.cmp eq` + direct calls, финальный
  `cir.unreachable`;
- недостающие объявления материализуются из типа в индексе;
- unresolved/non-exact/local-target пропускаются;
- пишется `stats.json` (transformed/skipped/counts).

### 1.4 Исполняемый корпус и C9/C10

- Корпус: 30 функций в 5 TU (`arith.c`, `tables.c`, `callbacks.c`,
  `support.c`, `app.c`), manifest как ground truth.
- `program/main.c` вызывает все безопасные функции и печатает checksum.
- Harness (`experiments/cir-lto/harness/run_experiment.py`) компилирует
  baseline нативно, optimized — из преобразованного CIR, линкует и сравнивает
  вывод.
- Рубрика: C9 «Index applied to CIR», C10 «Runtime semantics preserved»
  (critical), общий score 100 при корректной работе.
- Результат этапа: 10 exact calls, 2 direct + 8 guarded, 4 unresolved;
  runtime `2594305678` совпадает.

---

## 2. Этап 2 — import и inlining

### 2.1 Index как planner

- Tarjan SCC по direct call graph: callees получают меньший rank и
  импортируются первыми.
- `--import-budget` (по умолчанию 5000 ops), per-module
  `import_candidates` с `caller`, `callee`, `callee_module`, `ops`,
  `linkage`, `type`, `scc_rank`.

### 2.2 `cir-import-index`

Файл: `clang/lib/CIR/Dialect/Transforms/CIRImportIndex.cpp`.

- парсит source CIR из `<cir-dir>/<module>.cir` в тот же MLIRContext;
- строит dependency closure: internal-функции и глобалы импортируются
  рекурсивно;
- переименовывает внутренние символы в
  `__cir_import_<module>_<name>`, ставит internal linkage/private visibility;
- внешние определения не импортирует, но материализует declarations;
- переписывает symbol references, включая `global_view` в инициализаторах;
- перенаправляет direct calls в импортирующем модуле на локальные клоны;
- пишет `stats.json`.

### 2.3 CIR inliner

- Добавлен `CIRInlinerInterface`
  (`clang/lib/CIR/Dialect/Transforms/CIRInlinerInterface.cpp`,
  `clang/include/clang/CIR/Dialect/Transforms/CIRInlinerInterface.h`):
  `cir.return` обрабатывается как yield/branch при инлайне.
- Интерфейс регистрируется в `cir-opt`; там же регистрируется LLVM
  inliner-extension, иначе generic `--inline` падал на promised interface.
- Существующий тест `inline-indirect-call.cir` обновлён: direct calls теперь
  действительно инлайнятся, indirect остаётся.

### 2.4 C11 и результат

- C11 «ThinLTO import and inlining»: 7 проверок.
- Импортируются `foo_small`, `make_unary`, `apply_unary`; внутренний
  `small_bias` переименовывается; `id` материализуется declaration-ом;
  3 call site перенаправляются; клоны инлайнятся и удаляются symbol-DCE.
- Post-inline summary вскрывает новый факт: indirect call в
  `app_apply_unary` резолвится в `neg`.

---

## 3. Этап 2.5 — итеративный цикл, cleanup, no_inline

- Harness после inline повторно снимает summaries, строит второй индекс,
  применяет второй `cir-apply-index` и делает финальный CIR cleanup
  (`--cir-simplify --cir-canonicalize --cir-hoist-allocas`).
- `app_apply_unary → neg` превращается в прямой вызов; `app_make_unary`
  остаётся unresolved (negative control).
- C12 «Iterative re-index and post-inline devirtualization» (4 проверки).
- CIR эмитится с `-O2`: CIRGen не помечает все функции
  `optnone/no_inline`, как на `-O0`. Import больше не снимает `inline_kind`
  вслепую; настоящий `__attribute__((noinline))` сохраняется и уважается.
- В exactness добавлены `cir.lifetime.start/end` (появляются на `-O2`).
- Lit-тест `import-index.test` расширен functional `bar` с `noinline`.

---

## 4. Этап 3 — корректность символов, ABI, internalization

### 4.1 Linkage/visibility

- Index читает `linkage`, `visibility`, `sym_visibility` функций и глобалов.
- Классификация: strong / weak (`weak`, `weak_odr`, `linkonce`,
  `linkonce_odr`, `common`) / `available_externally` / local.
- Deterministic prevailing definition: strong побеждает weak; несколько
  strong — ошибка `multiple strong definitions` (флаг
  `--allow-multiple-definitions`).
- Для символа выводятся `strong_definitions`, `weak_definitions`,
  `available_externally_definitions`, `prevailing_definition`,
  `optimization_definition`, `cross_module_referenced`,
  `address_taken_modules`.

### 4.2 ABI-проверка

- Сверяются triple, target ABI, язык, `size_t`/`int` widths.
- Сверяются record layouts для одноимённых записей: kind, packed/padded,
  member kinds, layout-поля.
- При несовместимости index завершается ошибкой до symbol resolution; в
  успешном индексе есть `"abi_compatible": true`.
- Lit-тесты покрывают triple mismatch и record layout mismatch.

### 4.3 Internalization

- Кандидаты — hidden-символы с уникальным prevailing definition, без
  cross-module ссылок и без address-take вне своего модуля.
- `cir-internalize-index`
  (`clang/lib/CIR/Dialect/Transforms/CIRInternalizeIndex.cpp`) ставит
  internal linkage + private visibility и сбрасывает CIR visibility в
  default (LLVM требует default visibility для local linkage).
- В корпусе: weak `mul`; hidden `support_dispatch` и `support_slot`
  внутренне интернализуются; hidden `foo_large`, вызываемый из `app.c`,
  помечается `cross_module_referenced` и исключается.
- C13 «Linkage, ABI, internalization and reproducibility» (9 проверок).

### 4.4 Struct-member tables

- `getGlobalBase` проходит цепочку
  `get_member`/`get_element`/`cast`/`ptr_stride` до `cir.get_global`.
- Bottleneck-резолвер получил рекурсивный сбор targets из
  `const_array`/`const_record`/`const_vector`.
- `dispatch_struct` (`get_element(get_member(@dt))`) теперь resolved exact;
  devirtualization даёт ещё один guarded call.
- Метрики: summary 10/4, index 11/3, apply 11 (2 direct + 9 guarded),
  3 unresolved.

### 4.5 Aliases, available_externally, comdat

- Summary экспортирует `aliasee` и `comdat` для функций и глобалов.
- Index:
  - alias помечается `is_alias`/`aliasee` и никогда не считается телом для
    импорта или inline;
  - `available_externally` не даёт prevailing link definition, но сохраняет
    `optimization_definition` — представитель для import/inline/devirt;
  - comdat записывается (включая пустое имя C++ inline-группы);
  - alias/available исключены из internalization.
- Lit-тест `cir-lto-index-alias.test` покрывает function/global alias,
  available_externally и C++ comdat.

### 4.6 Воспроизводимость: module IDs

- Index output содержит `modules[].id` (label из имени summary) и
  `modules[].path`.
- Планы, targets, prevailing/optimization/address-taken модули используют
  стабильные ID (`arith`, `support`, ...), а не абсолютные пути.
- Это упрощает кэш, сравнение прогонов и будущий driver.

### 4.7 Profile-guided import

- `cir-lto-index --profile=profile.json` читает
  `{"functions": {"name": calls}}`.
- При наличии профиля:
  - кандидаты сортируются по call count (hot первыми);
  - cold-кандидаты (`calls == 0`) отклоняются
    (`import_cold_rejected`);
  - в кандидатах выводится `calls`, top-level `profile_guided: true`.
- Корпусный профиль `experiments/cir-lto/corpus/profile.json` держит все три
  импортируемые функции горячими; lit-тест проверяет cold rejection.

### 4.8 Кэш per-TU артефактов

- Harness считает content-addressed ключ из:
  - хэша исходника и всех `corpus/*.h`;
  - triple, версии/размера/mtime clang;
  - флагов `-O2 -fclangir -emit-cir`.
- Кэшируются CIR, summary и три bottleneck-отчёта.
- Warm run: **5/5 cache hits**, около 1.4 с; холодный прогон выполняет
  clang/cir-opt.
- `.cache/` добавлен в `.gitignore`.

### 4.9 Driver

- Reference driver — `experiments/cir-lto/harness/run_experiment.py`:
  compile → summary → index → apply → import/inline → re-summary → re-index →
  post-apply → internalize → cleanup → final summary → objects → link → run →
  grade.
- CLI: `--build-dir`, `--out`, `--inline-threshold`, `--profile`,
  `--cache-dir`, `--no-cache`, `--fail-under`.
- Standalone C++ `cir-lto` binary и распределённый кэш не реализованы;
  обвязка остаётся Python-драйвером эксперимента.

---

## 5. Итоговые метрики

| Метрика | Значение |
|---|---|
| Корпус | 30 функций, 5 TU |
| Direct / indirect edges | 14 / 14 |
| Summary | 10 resolved, 4 unresolved |
| Index | 11 resolved, 3 unresolved, 1 newly resolved |
| Resolution modes | 4 within, 6 cross-module target, 1 cross-module global, 3 unresolved |
| Exact target sets | 11 / 11 |
| Apply | 11 devirtualized: 2 direct + 9 guarded; 3 untouched |
| Import | 3 functions + 1 internal global; 1 declaration; 3 redirected calls |
| Post-inline | `app_apply_unary → neg`; `app_make_unary` unresolved |
| Final app summary | direct `app_apply_unary → neg`; 1 remaining indirect |
| Linkage | weak `mul`, 1 deterministic prevailing definition |
| Internalization | 2 internalized; 1 hidden excluded (`foo_large`) |
| Runtime | `2594305678` (baseline == optimized) |
| Cache | warm 5/5 hits |
| Rubric | 13 критериев, 87 проверок, 100/100 (A) |

Финальный набор CIR-анализов/преобразований:

- `cir-bottleneck-report` (Analysis)
- `cir-emit-summary` (Analysis)
- `cir-apply-index` (Transforms)
- `cir-import-index` (Transforms)
- `cir-internalize-index` (Transforms)
- `CIRInlinerInterface` (Transforms, extension для generic `--inline`)
- `cir-lto-index` (tool)
- `experiments/cir-lto` (corpus, manifest, profile, harness, rubric)

Ключевые исходники:

```
clang/include/clang/CIR/Dialect/Passes.td
clang/include/clang/CIR/Dialect/Passes.h
clang/include/clang/CIR/Dialect/Transforms/CIRInlinerInterface.h
clang/lib/CIR/Dialect/Analysis/CIRBottleneckReport.cpp
clang/lib/CIR/Dialect/Analysis/CIREmitSummary.cpp
clang/lib/CIR/Dialect/Transforms/CIRApplyIndex.cpp
clang/lib/CIR/Dialect/Transforms/CIRImportIndex.cpp
clang/lib/CIR/Dialect/Transforms/CIRInternalizeIndex.cpp
clang/lib/CIR/Dialect/Transforms/CIRInlinerInterface.cpp
clang/tools/cir-lto-index/cir-lto-index.cpp
```

Lit-тесты:

```
clang/test/CIR/Analysis/bottleneck-report.c
clang/test/CIR/Analysis/emit-summary.c
clang/test/CIR/Analysis/struct-table-resolution.c
clang/test/CIR/Tools/cir-lto-index.c
clang/test/CIR/Tools/cir-lto-index-linkage.test
clang/test/CIR/Tools/cir-lto-index-alias.test
clang/test/CIR/Tools/cir-lto-index-profile.test
clang/test/CIR/Transforms/apply-index.test
clang/test/CIR/Transforms/import-index.test
clang/test/CIR/Transforms/internalize-index.test
clang/test/CIR/Transforms/inline-indirect-call.cir
```

---

## 6. Проверка

- Полный CIR lit-suite: **1593 test, 1530 passed, 62 unsupported,
  1 expected fail**, exit 0.
- Harness: **100/100 (A)**, 13 критериев, 87 проверок.
- Проверена чувствительность рубрики: порча resolution/index/apply/final
  summary/import stats/internalization/linkage ломает соответствующие
  проверки C4/C6/C9/C10/C11/C12/C13.
- Runtime-оракул: baseline и optimized печатают одинаковый checksum.
- Детерминизм: summaries и index байт-идентичны при повторном прогоне;
  кэш не влияет на результат.

## 7. Что осталось за рамками

- Полное weak/ODR разрешение: aliases сейчас распознаются, но не участвуют
  в оптимизациях; `available_externally` даёт representative только для
  функций; comdat не используется для ODR-группировки.
- Internalization без переименования: hidden-символы с cross-module
  ссылками остаются external.
- Lazy import: import парсит source-модули целиком (хотя только те, что
  указаны в import list); нет per-function lazy loading.
- Cost model статический, профиль — упрощённый JSON call count; нет PGO
  branch/block hotness и inline cost модели.
- Нет standalone `cir-lto` driver/демона, распределённого кэша и
  параллельного backend; harness последовательный.
- ABI-проверка не сравнивает полные type graphs/debug info.
- Полноценный C++ корпус (ODR, vtables, exceptions, TLS) не добавлен.

## 8. Следующие шаги

1. Полное symbol resolution: alias targets, available_externally в
   import/devirt, comdat/ODR, aliases на globals.
2. Internalization с переименованием/промоушеном или import всех
   cross-module ссылок.
3. Lazy per-function import + module hash/cache на уровне инструментов.
4. PGO/hotness и cost model импорта/инлайна.
5. Standalone `cir-lto` driver, параллельный backend, CI regression gate.
6. C++/ODR/EH/TLS корпус и scale-бенчмарки (Stage 4.1 начат — см. §9).

---

## 9. Stage 4.1 — scale harness на реальных C-программах

Дата: **2026-12-13**.

### 9.1 Что добавлено

Новый каталог `experiments/cir-lto/scale`:

- `programs.json` — манифест из 4 реальных multi-TU MiBench-программ,
  22 TU;
- `run_scale.py` — полный CIR pipeline + native baseline + runtime/
  code-size метрики + triage;
- `README.md` — методика, команды, результаты, ограничения.

Выбранные программы:

| Программа | TU | Зачем |
|---|---:|---|
| `basicmath_large` | 4 | крупные арифметические функции, `libm`, большой float-вывод |
| `fft` | 3 | маленькие cross-TU helpers, `libm` |
| `blowfish_bftest` | 7 | крупные cross-TU crypto-функции, старый K&R C |
| `bitcount` | 8 | static function-pointer table, 6 целей в других TU |

Для старых исходников в манифесте заданы source-compat флаги:
`-include stdio.h/string.h` (basicmath), `-include string.h/fourier.h`
(FFT), `-std=gnu89` (blowfish). Native baseline компилируется с теми же
флагами.

Pipeline harness:

1. native baseline: каждый TU `clang -O2 -c`, затем link;
2. CIR: `clang -cc1 -O2 -fclangir -emit-cir` с `-resource-dir` и
   системными include-путями;
3. summaries → `cir-lto-index`;
4. `cir-apply-index`;
5. re-summary + re-index **после devirt** — это важно, потому что
   devirtualization создаёт новые direct cross-module edges;
6. import по post-devirt index → `--cir-flatten-cfg --inline --symbol-dce`;
7. post-inline summary/index → второй apply;
8. internalize + CIR cleanup;
9. `clang -cc1 -O2 -fclangir -emit-obj` → link;
10. warm run для сравнения вывода, затем interleaved timed runs
    (baseline/optimized, порядок чередуется).

Сравнение вывода:

- `exact` — нормализованный stdout байт-в-байт;
- `numeric` — текст совпадает, float-токены сравниваются с
  absolute/relative tolerance (basicmath, FFT);
- нормализация `clock_time` заменяет `Time: ... sec.`;
- нормализация `best_worst` удаляет строки `Best`/`Worst` (bitcount
  выбирает их по времени, поэтому они недетерминированы);
- exit code должен совпадать и быть равен 0.

Метрики: direct/indirect edges, resolved/exact, cross-TU targets,
import candidates, apply direct/guarded/skipped, imported functions/
globals/redirects, final indirect calls, CIR ops/call ops/import markers,
object `.text` через `llvm-size`, native vs CIR runtime (median повторов),
native build time vs полный CIR pipeline time.

### 9.2 Результаты

Оба режима — **4/4 pass**, вывод всех программ совпадает.

| Режим | Импорты | Redirects | Final indirect | Native build | CIR pipeline |
|---|---:|---:|---:|---:|---:|
| threshold 40 | 1 функция | 1 | 0 | 1.69 с | 6.23 с |
| threshold 300 | 7 функций + 2 глобальные переменные | 23 | 0 | 1.63 с | 6.49 с |

> Эти цифры — исторический прогон Stage 4.1. После Stage 4.2 (clone safety,
> bounded inliner, closure budget) пайплайн перезапущен; актуальные метрики —
> в §10.4.

Результаты threshold 300 (`scale/out/latest`):

| Программа | Devirt | Импорты | Object `.text` native/CIR | Runtime native/CIR |
|---|---:|---:|---:|---:|
| basicmath_large | 0 | `SolveCubic`, `usqrt` | 3.6 / 3.3 KiB | 168.30 / 167.90 ms (1.00x) |
| fft | 0 | `IsPowerOfTwo`, `NumberOfBitsNeeded`, `ReverseBits` | 3.1 / 2.3 KiB | 34.83 / 34.89 ms (1.00x) |
| blowfish_bftest | 1 direct | `BF_set_key`, `BF_ecb_encrypt` | 19.4 / 40.7 KiB | 5.93 / 6.05 ms (0.98x, шум) |
| bitcount | 1 guarded, 7 targets (6 cross-TU) | 0 | 3.0 / 2.3 KiB | 217.67 / 217.55 ms (1.00x) |

Ключевые наблюдения:

- **bitcount** — главный cross-TU indirect case. Summary разрешает 7 целей
  точно, 6 из них в других TU. `cir-apply-index` делает одну guarded-цепочку
  из 7 direct calls; final indirect = 0. Import не срабатывает, потому что
  все цели address-taken.
- **basicmath** — при threshold 300 импортируются `SolveCubic` и `usqrt`
  (283 и 102 ops), 11 redirected calls. CIR ops растут 1100 → 3148 из-за
  клонирования/inlining, но object `.text` даже меньше native.
- **fft** — 3 импорта, 3 redirected calls; object `.text` 3.1 → 2.3 KiB.
- **blowfish** — 1 direct devirt (цель в том же модуле), 2 импорта,
  9 redirected calls; object `.text` 19.4 → 40.7 KiB (**2.1x code bloat**),
  runtime ниже 10 ms и не является доказательством.
- При threshold 40 импортируется только один helper FFT: все реальные
  функции basicmath/blowfish имеют 100–1674 ops и не проходят cutoff.
- CIR object `.text` меньше native для 3 из 4 программ в обоих режимах.
- Runtime везде ≈1.00x. Ускорения пока нет: workload'ы короткие/memory-bound,
  import selection size-based, а imported external definitions остаются в
  исходных TU.
- CIR pipeline в 3–5 раз дольше native раздельной компиляции; это цена
  summaries/index/apply/import/inline/cleanup и повторной эмиссии.

### 9.3 Найденные и исправленные баги

1. **`cir_private` считался strong linkage.**
   CIR string literals — это private-глобалы `.str` в каждом TU. Индекс
   видел несколько strong definition с одним именем и падал:
   `multiple strong definitions of '.str'`.
   Исправлено в `cir-lto-index` и `cir-apply-index`: `isLocalLinkage`
   принимает `cir_private`. Добавлен regression-тест в
   `clang/test/CIR/Tools/cir-lto-index.c`: одинаковые private string
   literals в двух модулях должны остаться local.
2. **Generic MLIR inliner не обрабатывает ранние return во вложенных
   регионах.**
   Если callee делает `return` внутри `cir.if`/`cir.scope`, после inlining
   в caller остаётся `cir.return` с чужим типом и verifier падает. Оба
   harness'а теперь запускают `--cir-flatten-cfg` перед `--inline`.
   Добавлен lit-тест
   `clang/test/CIR/Transforms/inline-early-return.c`.

### 9.4 Ограничения и выводы

- Size cutoff 40 откалиброван на игрушечных функциях и не подходит для
  реального кода. 300 импортирует крупные функции, но даёт code bloat без
  runtime-выигрыша. Нужен profile/hotness-driven import и cost model.
- Address-taken функции не импортируются. Для чистых функций это можно
  было бы разрешить, но клон с module-local static state получил бы
  отдельное состояние; в summary пока нет факта «функция владеет локальным
  mutable state».
- Internalization на MiBench не проверяется: все определения имеют
  default visibility, поэтому internalize plan пуст. Нужен вариант сборки
  с `-fvisibility=hidden`.
- Blowfish/FFT слишком короткие (<10 ms), их runtime — шум. Basicmath и
  bitcount (~0.17–0.22 с) измеряются устойчивее, но всё равно дают 1.00x.
- CIR ops — текстуальная оценка до LLVM; cloning/inlining её завышает.
  Для code size нужно смотреть object `.text`.
- Нет файловых/input-dependent бенчмарков (`adpcm`, `gsm`), нет
  profile-guided варианта scale-прогона (хотя индекс поддерживает
  `--profile`), нет native LTO baseline (`-flto`).
- Harness последовательный, без per-TU кэша; standalone `cir-lto` и
  параллельный backend остаются Stage 4.3.

### 9.5 Проверка и артефакты

- Scale: threshold 40 — 4/4 pass; threshold 300 — 4/4 pass, 0 warnings.
- Основной 30-function harness после исправлений: **100/100 (A)**.
- Targeted CIR lit (Tools/Analysis/Transforms): **206/206**.
- Полный CIR lit-suite: **1594 test, 1531 passed, 62 unsupported,
  1 expected fail**, exit 0.
- Артефакты:
  `experiments/cir-lto/scale/out/latest/{results.json,report.md}`,
  `experiments/cir-lto/scale/out/threshold-40/{results.json,report.md}`.
- Воспроизведение:

```bash
python3 experiments/cir-lto/scale/run_scale.py \
    --out experiments/cir-lto/scale/out/threshold-40
python3 experiments/cir-lto/scale/run_scale.py --inline-threshold 300
python3 experiments/cir-lto/scale/run_scale.py \
    --only bitcount --repeats 1
```

### 9.6 Следующие шаги

1. Profile-guided import на bitcount/basicmath вместо size cutoff; убрать
   blowfish code bloat.
2. Hidden-visibility вариант для internalization на реальном коде.
3. Разрешить import address-taken чистых функций после добавления в
   summary факта о локальном состоянии.
4. File/input-based MiBench (`adpcm`, `gsm`) с input hashing.
5. Сравнение с native LTO (`-flto`) как вторым baseline.
6. Lazy per-function import, tool-level cache, параллельный backend
   (Stage 4.3).

---

## 10. Stage 4.2 — clone safety, aliases/COMDAT и production-бенчмарки

Дата: **2026-12-13**.

### 10.1 Clone-safety в summary

В `cir-summary` добавлены per-function факты:

- `uses_local_state` — функция использует module-local mutable global
  (напрямую или через local-linkage зависимости); read-only static table
  считается безопасным;
- `uses_tls`, `uses_guarded_static`, `uses_eh`, `uses_varargs`;
- `inline_kind` (`no_inline`) и `body_fingerprint` (hash тела без
  локаций/AST-атрибутов).

Факты распространяются по local-linkage зависимостям (fixed point), потому
что import клонирует весь closure. Для глобалов добавлены `is_tls` и
`has_dynamic_init_guard`. Varargs детектируется по vararg-типу функции и
операциям `cir.va_start/va_end/va_copy/va_arg`.

### 10.2 Index/import

- Import candidates блокируются с причинами `local_state`, `tls`,
  `guarded_static`, `eh`, `varargs`, `no_inline`, `closure_budget`.
- Pure address-taken функции теперь импортируются: клон не утекает по адресу
  и не дублирует state. Это позволило bitcount импортировать 6 целей.
- Function alias резолвится до aliasee для тела import, а call site
  перенаправляется с alias spelling (`import_name`). Global alias таблицы
  резолвится до aliasee global для devirtualization.
- `available_externally` используется как optimization representative.
- COMDAT: `comdat_groups` с representative, `body_fingerprint` и
  `odr_consistent`; COMDAT исключён из internalization. Пустой C++ comdat
  трактуется как per-symbol ODR unit.
- Import budget считает **local closure** кандидата, а не только ops root.
  Harness дополнительно ограничивает MLIR inliner
  `--inlining-threshold=100` (по умолчанию inliner безлимитный).
- ABI-проверка игнорирует anonymous records (`anon.N`), incomplete records и
  named records без layout.

### 10.3 Harness и production-набор

В scale-harness добавлены:

- `--inlining-threshold`;
- `compare.mode = "bytes"` для бинарного stdout;
- `generate_input` + `stdin` для детерминированного 4 MiB входа;
- `include_dirs` в манифесте;
- метрики `import_rejections`/`closure_ops`.

Production manifest `programs-production.json`, 33 TU:

| Программа | TU | Импорты | Redirects | Object `.text` native/CIR | Runtime |
|---|---:|---:|---:|---:|---:|
| bzip2 1.0.8 | 8 | 5 | 20 | 99.7 / 101.9 KiB | 266.03 / 266.39 ms (1.00x) |
| zlib 1.3.1 minigzip | 16 | 23 | 43 | 90.7 / 110.3 KiB | 116.20 / 115.98 ms (1.00x) |
| lz4 1.9.4 CLI | 9 | 93 | 112 | 217.3 / 131.2 KiB | 116.80 / 116.35 ms (1.00x) |

Итого: **3/3 pass**, сжатые потоки byte-identical, 121 импортированная
функция + 53 глобала, 175 redirects, CIR ops 116 894 → 221 376, native build
9.45 с vs CIR pipeline 33.81 с, wall 49.1 с. Object text 1.02x/1.22x/0.60x
native. Runtime нейтральный.

Lua 5.4.7 вынесена в `programs-heavy.json` (33 TU) как stress case. После
Stage 4.2 фиксов она **проходит** с идентичным выводом: 222 импортированные
функции + 50 глобалов, 473 redirects, CIR ops 102k → 1.29M, но object
`.text` 239 KiB → 1.01 MiB (4.3x) и runtime 1.12 → 1.66 с (0.68x), build
238 с. Это наглядный аргумент за profile/hotness cost model; в production
pass/fail gate Lua не входит.

### 10.4 MiBench после Stage 4.2

Threshold 40: 4/4 pass, 2 импорта, 2 redirects, build 1.70 / 6.44 с.
Threshold 300: 4/4 pass, 12 функций + 3 глобала, 23 redirects, bitcount
импортирует 6 чистых address-taken целей; build 1.70 / 6.67 с. Bounded
inliner убрал blowfish bloat: `.text` 19.4 → 19.2 KiB вместо 2.1x.

### 10.5 Найденные и исправленные баги

1. **Null-атрибут union члена.** `initializerTargetsExact` вызывал
   `isa<cir::ZeroAttr>` на null attr для неинициализированных членов union;
   Lua `expdesc` дал segfault. Добавлен null-check; найден на lcode/lstrlib.
2. **Goto/label mismatch после inline.** bzip2 использует `goto`; flatten
   сохранял `cir.goto`, и inliner ломал label'ы. Перед inline теперь идёт
   `--cir-goto-solver` (после flatten).
3. **False ABI mismatch.** Anonymous `anon.N` и complete records без layout
   сравнивались как ABI-типы; после import это давало ложные ошибки на
   `_IO_FILE`/`CClosure`. Такие records исключены из сравнения; records с
   layout сравниваются по-прежнему.
4. **Unlimited inliner + неверный budget.** MLIR inliner по умолчанию
   инлайнит всё; lz4 разросся до 4.3M CIR ops / 6.7x `.text`. Bounded
   inliner + closure budget вернули object text к 0.60x native.
5. **Varargs.** Импорт vararg-функций/функций с `va_start` приводил к
   `va_start called in a non-varargs function`; добавлен факт
   `uses_varargs` и reject `varargs`.
6. **Address-taken pure functions.** Разрешены после появления state-фактов;
   bitcount импортирует 6 целей вместо 0.
7. **Generic inliner инлайнил vararg/EH функции.** `luaL_error` и похожие
   функции после inlining оставляли `cir.va_start` в non-vararg caller, и
   ABI lowering падал (`va_start called in a non-varargs function`).
   `CIRInlinerInterface::isLegalToInline` теперь запрещает vararg и EH
   callable; добавлен lit-тест `inline-varargs.c`.

### 10.6 Тесты

Новые lit-тесты:

```
clang/test/CIR/Analysis/emit-summary-safety.c
clang/test/CIR/Analysis/emit-summary-cxx-safety.cpp
clang/test/CIR/Analysis/emit-summary-union.c
clang/test/CIR/Tools/cir-lto-index-safety.test
clang/test/CIR/Tools/cir-lto-index-budget.test
clang/test/CIR/Tools/cir-lto-index-alias-cross.test
clang/test/CIR/Tools/cir-lto-index-available.test
clang/test/CIR/Tools/cir-lto-index-comdat.test
clang/test/CIR/Tools/cir-lto-index-anon-abi.test
clang/test/CIR/Transforms/import-local-target.test
clang/test/CIR/Transforms/inline-early-return.c
clang/test/CIR/Transforms/inline-varargs.c
clang/test/CIR/Tools/cir-lto-index-hot.test
```

### 10.7 Проверка и артефакты

- Основной 30-function harness: **100/100 (A)**, 13 критериев.
- Полный CIR lit-suite: **1606 test, 1543 passed, 62 unsupported,
  1 expected fail**, exit 0.
- Production suite: **3/3 pass**, сжатые потоки byte-identical.
- MiBench: threshold 40 — 4/4 pass (2 imports); threshold 300 — 4/4 pass
  (12 функций + 3 глобала).
- Lua heavy stress: 1/1 pass по выводу, но 4.3x code size и 0.68x runtime.
- Артефакты:
  `experiments/cir-lto/scale/out/production/{results.json,report.md}`,
  `out/latest`, `out/threshold-40`, `out/heavy` (Lua stress).

### 10.8 Ограничения и следующие шаги

- Production import остаётся статическим: ops + closure budget, без profile
  hotness; можно импортировать десятки мелких функций.
- TLS/EH/guarded static/varargs блокируются, а не моделируются.
- Internalization на production не проверена (default visibility).
- Lua stress теперь проходит, но static import/inlining даёт 4.3x code size
  и 0.68x runtime; нужен profile/hotness и, возможно, отказ от агрессивного
  inline на больших программах.
- Summary хранит полный type spelling на функцию; на struct-heavy Lua это
  ~83 MiB initial summaries. Нужен compact type image/type-ID schema.
- Нет standalone `cir-lto`, tool-level cache и параллельного backend
  (Stage 4.3).

---

## 11. Stage 4.3 — performance attribution и profile-guided import

Дата: **2026-12-13**. Цель: понять, откуда может быть runtime-прирост, а не
только корректность.

### 11.1 Что добавлено

- `cir-lto-index`: `--hot-inline-threshold` (hot-функции выше обычного
  ops cutoff), `--hot-closure-budget` (ограничение размера hot closure).
- Scale harness: `--profile-dir`, `--hot-inline-threshold`,
  `--hot-closure-budget`, `--skip-import` (devirt-only).
- gprof-профили `scale/profiles/{bzip2,zlib_minigzip,lz4}.json`.
- `scale/PERFORMANCE.md` — атрибуция по вариантам.

### 11.2 Варианты на 32 MiB input (median, 5–7 повторов)

| Программа | native sep | native LTO | CIR devirt | CIR full | CIR profile |
|---|---:|---:|---:|---:|---:|
| bzip2 | 2.021 | 2.135 | **1.855** | 1.927 | 2.033 |
| zlib | **0.892** | 0.911 | 1.033 | 1.048 | 0.976 |
| lz4 | **0.802** | 0.783 | 0.844 | 0.888 | 0.898 |

Native LTO строился через `-flto -c` → `llvm-link` → `opt -O2` → `llc`.
CIR devirt — `--skip-import`; CIR full — bounded import; CIR profile —
hot threshold 3000 + hot closure budget 1000.

Object `.text` (KiB):

| Программа | native sep | CIR devirt | CIR full | CIR profile |
|---|---:|---:|---:|---:|
| bzip2 | 99.7 | **80.2** | 101.9 | 97.3 |
| zlib | 90.7 | **78.4** | 110.3 | 94.3 |
| lz4 | 217.3 | **105.5** | 131.2 | 125.8 |

### 11.3 Bitcount: hot indirect dispatch, 50M

| Вариант | Runtime | Относительно native |
|---|---:|---:|
| native separate | 2.016 | 1.00x |
| CIR no devirt | 1.976 | 0.98x |
| CIR devirt only | **1.915** | **0.95x** |
| CIR devirt + import 40 | 1.930 | 0.96x |
| CIR devirt + import 300 | 2.189 | 1.09x |

Единственный измеримый CIR-специфичный выигрыш: devirtualization горячего
7-target table call даёт ~3% к CIR без devirt и ~5% к native. Агрессивный
import целей ухудшает результат.

### 11.4 Lua

Native 1.291 с, native LTO 1.170 с (0.91x), CIR full 1.659 с (1.29x).
У native LTO есть ~9% headroom, но текущий CIR import съедает его на
code duplication.

### 11.5 Выводы: за счёт чего может быть прирост

1. **Devirtualization горячих indirect calls + selective inlining** — самый
   ясный CIR-specific источник (bitcount 3–5%). Нужны callback/vtable-heavy
   workload'ы, а не compression.
2. **Убрать over-import.** CIR devirt-only меньше и быстрее CIR full на всех
   production-программах. Текущий import по статическому ops/closure budget
   не окупается.
3. **Hotness-aware import малого размера.** Profile-guided import уменьшил
   импорты 121 → 50 и код, но hot compression-ядра слишком велики; нужен
   profitability model (call-site heat + closure + inline benefit), а не
   только call count.
4. **CIR backend/lowering gap больше LTO headroom.** CIR быстрее native на
   bzip2 (0.92x), но медленнее на zlib (1.16x) и lz4 (1.05x). Улучшение
   CIR→LLVM lowering/оптимизаций важнее дополнительного импорта.
5. **Native LTO на compression почти не даёт выигрыша** (bzip2 1.06x,
   zlib 1.02x, lz4 0.98x); на Lua — 0.91x. Межмодульная оптимизация сама по
   себе не гарантирует прирост.

### 11.6 Следующие шаги

1. Сделать devirt-only дефолтом production pipeline, import — opt-in.
2. Cost model: импортировать только hot small callees; крупные hot-ядра
   девиртуализировать без импорта.
3. Добавить callback/qsort/vtable-heavy бенчмарки для измерения devirt+inline.
4. Сравнить CIR lowering с native LTO на одинаковом source и изолировать
   backend gap.
5. Перейти на PGO instrumentation/branch counters вместо gprof self-time.

### 11.7 Проверка

- Production devirt-only: 3/3 pass, 0 imports, `.text` 80.2/78.4/105.5 KiB.
- Profile-guided production: 3/3 pass, 50 imports, `.text` 97.3/94.3/125.8 KiB.
- Полный CIR lit-suite остаётся зелёным; добавлен
  `cir-lto-index-hot.test`.

---

## 12. Stage 4.4a — devirt-only default, import opt-in, profit model

Дата: **2026-12-13**. Цель: перестать импортировать «всё, что проходит по
размеру», и разделить девиртуализацию на безопасную (single-target) и
спекулятивную (multi-target, окупается только с inline).

### 12.1 Что изменено

- Scale harness (`run_scale.py`):
  - по умолчанию import выключен; включается `--import`;
  - `--import-mode {profit,all}` (default `profit`), `--import-max-closure-ops`
    (200), `--import-min-calls` (1000);
  - `--devirt-max-guarded-targets` (default 1 без import, unlimited с import);
  - `--pin-cpu` — timed runs под `taskset -c`, чтобы уменьшить WSL2 migration
    noise.
- `cir-apply-index`: pass option `max-guarded-targets`; multi-target rewrite
  выше лимита пропускается с reason `target_limit`.
- `cir-lto-index`: profit mode. При profile-guided import root должен иметь
  `calls >= --import-min-calls`; в любом случае closure не больше
  `--import-max-closure-ops`. Новые reasons: `profit_cold`,
  `profit_closure`. Метаданные `import_mode`, `import_max_closure_ops`,
  `import_min_calls` пишутся в индекс.
- `run_native_lto.py` — воспроизводимый native LTO baseline
  (`llvm-link` → `opt -O2` → `llc -relocation-model=pic` → PIE link).
- Тесты: `cir-lto-index-profit.test`; harness rubric C9 принимает `switch`
  как валидный multi-target rewrite.

### 12.2 Результаты production (32 MiB, 9 pinned repeats)

| Программа | native sep | CIR devirt default | CIR profit import | native LTO |
|---|---:|---:|---:|---:|
| bzip2 | 1.772 | 1.772 (best 1.722) | 1.772 (0 imports) | 0.9997x* |
| zlib | 0.820 | 0.819 | 0.820 (6 imports) | 1.0001x* |
| lz4 | 0.721 | 0.671 (best 0.670) | 0.721 (0 imports) | 1.0003x* |

`*` native-LTO отношения измерены в отдельной pinned-сессии; абсолютные
времена в ней на один 7% WSL2 frequency bin медленнее. Native LTO на
compression нейтрален. CIR profit импортировал в zlib 6 функций
(`adler32`, `crc32`, `_tr_flush_bits`, `bi_flush`) и вырос по `.text` с
83.3 до 101.9 KiB без изменения runtime. Модель корректно отклонила крупные
hot closures lz4 и stateful candidates bzip2.

## 13. Stage 4.4b — callback и C++ virtual dispatch benchmarks

### 13.1 Что добавлено

- `benchmarks/dispatch-c`: 5 TU, exact 8-slot function-pointer table.
  `table.c` содержит `const dispatch_fn dispatch_table[8]`, обработчики — в
  двух других TU, hot loop — в `engine.c`. 200M событий, детерминированный
  xorshift, checksum в stdout.
- `benchmarks/dispatch-cxx`: 4 TU, четыре derived-класса с out-of-line
  virtual `apply`, hot virtual call через base pointer. `-fno-rtti`, без
  exceptions и C++ runtime.
- `programs-dispatch.json`, `profiles/dispatch_c.json`.

### 13.2 Результаты (pinned medians)

| Вариант dispatch-c | Runtime | vs native |
|---|---:|---:|
| native sep | 1.722 (best 1.620) | 1.00x |
| CIR default (target_limit) | 1.722 (best 1.671) | 1.00x |
| CIR guarded chain, without inline | 2.021 | 0.83x |
| CIR switch, without inline | 1.921 | 0.87x |
| CIR profit import (8 handlers) | 1.620 (best 1.570) | 1.03x best |
| native LTO (PIC) | 1.610 | 1.00–1.03x |

Главный вывод: multi-target devirt без inline — pessimization. Guarded chain
добавляет до 7 сравнений, switch — второй indirect branch; исходный код имел
один предсказуемый indirect call. С profit import все 8 hot small handlers
инлайнятся, switch превращается в jump table; CIR убирает 16% регрессии
относительно switch без inline и достигает уровня native LTO (best-case
примерно на 3% ниже native separate).

C++ virtual dispatch: native 1.771, CIR 1.771 (1.00x). Indirect call остался
unresolved: summary не умеет идти `vptr → vtable[slot]`. Это не backend gap,
а следующий analysis gap; closed-world/hidden-class vtable resolution —
следующий шаг.

### 13.3 Table-order devirtualization

Чтобы switch был возможен, добавлена цепочка:

1. `cir-emit-summary`: для exact array-of-function-pointers эмитит
   `function_target_order` — цели в порядке слотов.
2. `cir-lto-index`: парсит/сохраняет порядок; в `resolved_indirect_calls`
   пишет `ordered_global` и `ordered_targets`.
3. `cir-apply-index`: матчит
   `load(get_element(get_global(table), index))` и заменяет вызов на
   `cir.switch(index)` с `cir.case` на каждый слот, direct call и
   `cir.break`.

Тесты: `emit-summary.c` (порядок `sub,add` при sorted target set `add,sub`),
`apply-index-table.test` (switch, target_limit).

## 14. Stage 4.5 — backend parity: lz4 и target flags

### 14.1 Причина lz4 gap

Scale harness компилировал CIR через `clang -cc1`, но не передавал
language/target флаги драйвера. В частности отсутствовал
`-fgnuc-version=4.2.1`, поэтому `__GNUC__` не был определён. В lz4:

```c
#ifdef __GNUC__
#  define LZ4_FORCE_INLINE static inline __attribute__((always_inline))
#else
#  define LZ4_FORCE_INLINE static inline
#endif
```

Без `always_inline` CIR оставлял `LZ4HC_Insert` и другие hot kernels
вызовами; native их инлайнил. CIR-объект был подозрительно маленьким
(~105 KiB vs 217 KiB), а runtime — примерно на 10% хуже.

### 14.2 Исправление

`discover_target_flags` теперь берёт из `clang -###`:

- `-target-cpu`, `-tune-cpu`, `-mrelocation-model`, `-pic-level`,
  `-pic-is-pie`;
- `-fmath-errno`, `-ffp-contract=on`, `-vectorize-loops`, `-vectorize-slp`,
  `-faddrsig`;
- `-fgnuc-version=4.2.1`.

Флаги передаются и в CIR compile, и в emit object. После этого lz4 CIR
эмитит `always_inline`, `.text` становится ~199 KiB (native 212 KiB), а
best-case runtime — 0.670 с vs 0.670 с native (было 0.800 с). bzip2
best-case ~3% быстрее native, zlib равен. Native LTO на compression
нейтрален, то есть backend gap в основном был не в lowering, а в потере
source-level атрибутов.

### 14.3 Проверка

- Полный CIR lit-suite: 1609 тестов, 1546 passed, 62 unsupported,
  1 expectedly failed.
- Main harness: 100/100.
- Production: 3/3 pass, byte-identical compressed streams.
- Dispatch: 2/2 pass; C++ unresolved ожидаемо.
- Новые тесты: `cir-lto-index-profit.test`, `apply-index-table.test`,
  `always-inline-gnuc.c` (always_inline при `-fgnuc-version` и inline_hint без
  него), обновлён `emit-summary.c` (`function_target_order`).

## 15. Итоговое состояние Stage 4.5

Работает:

- devirt-only default с single-target rewrite и `target_limit` для
  multi-target;
- opt-in import с profit model и clone safety;
- exact table order → `cir.switch` → jump table;
- C callback benchmark с mechanism-level CIR-выигрышем: switch + inline
  убирает 16% регрессии и достигает native LTO (best-case ~3% ниже native
  separate);
- native LTO baseline и pinned-измерения;
- backend parity на production, включая lz4 после фикса `__GNUC__`.

Осталось (C++ vtable resolution закрыт в §16):

- benefit/cost model вместо size/call-count гейтов;
- local/struct dispatch tables и casts;
- ternary/select parity и bare-metal Linux для устранения WSL2 timing
  quantization.

---

## 16. Stage 4.6 — closed-world virtual dispatch promotion

Дата: **2026-12-13**. Цель: закрыть analysis gap `vptr → vtable[slot]` и
проверить, даёт ли C++ devirtualization runtime-выигрыш.

### 16.1 Что добавлено

- `cir-emit-summary`:
  - для `#cir.vtable` пишет `vtable_slots` — функции в порядке слотов от
    address point;
  - для indirect call распознаёт
    `get_virtual_fn(load(get_vptr(obj)))[slot]` и пишет `virtual`,
    `virtual_record`, `virtual_slot`, `virtual_fn_type`.
- `cir-lto-index`:
  - `--promote-virtual`, `--max-promotion-targets`;
  - собирает closed-world кандидатов по всем vtable-слотам, фильтрует по
    сигнатуре без учёта `this`;
  - с профилем сортирует по call count, отбрасывает cold targets и оставляет
    top-N;
  - пишет `promotion_candidates` с `fallback=true` (набор не exact).
- `cir-apply-index`:
  - promotion plan превращается в guarded direct call: сравнение loaded
    function pointer, bitcast `this` к derived-классу, fallback — исходный
    indirect call; `cir.unreachable` не используется;
  - fallback помечается `cir.promotion_fallback`, и summary не считает его
    virtual call при повторном индексе, поэтому promotion идемпотентен;
  - stats kind `promoted`.
- Benchmarks:
  - `dispatch-cxx-iface` — abstract interface, одна реализация, 1B вызовов;
  - `dispatch-cxx-skew` — 4 класса, распределение 90/7/2/1, профиль
    `profiles/dispatch_cxx_skew.json`.
- Тесты: `emit-summary-vtable.cpp`, `cir-lto-index-virtual.test`,
  `apply-index-promote.test`.

### 16.2 Результаты

`dispatch-cxx-iface`, 1B вызовов, pinned 9 повторов:

| Вариант | Runtime | vs native | `.text` |
|---|---:|---:|---:|
| native-sep | 2.373 | 1.00x | 528 B |
| CIR devirt-only | 2.373 | 1.00x | 296 B |
| CIR promote + inline | **2.323** | **1.022x** | 347 B |

`dispatch-cxx` (4 класса, uniform), 200M:

| Вариант | Runtime | vs native |
|---|---:|---:|
| native-sep | 1.771 | 1.00x |
| CIR promote top-5 + inline | 1.822 | 0.97x |

`dispatch-cxx-skew` (90/7/2/1), 200M: native 0.719, CIR promote top-1 +
inline 0.718 — parity. Профиль выбирает AddOp (90%), но indirect predictor и
так хорошо предсказывает доминирующую цель.

### 16.3 Выводы

- C++ interface devirtualization даёт небольшой, но воспроизводимый выигрыш
  (~2%) на длинной нагрузке: indirect call становится direct + inline.
- Multi-target guarded chain не заменяет jump table: на uniform четырёх
  классах promotion + inline проигрывает ~3%.
- Indirect branch predictor современных CPU хорошо справляется с
  monomorphic/skewed virtual calls; выигрыш остаётся только там, где удаётся
  убрать вызов и встроить тело.
- Побочная находка: CIR lowering вложенного `?:` даёт цепочку зависимых
  `select`/`cmov`, тогда как native Clang — ветки. На skewed benchmark это
  дало ~37% разрыва до переписывания выбора на `if/else`. Это отдельный
  backend parity gap.

### 16.4 Проверка

- Полный CIR lit-suite: 1612 тестов, 1549 passed, 62 unsupported,
  1 expectedly failed.
- Main harness: 100/100.
- Dispatch suite: все программы pass; byte-exact output.
- Новые тесты: `emit-summary-vtable.cpp`, `cir-lto-index-virtual.test`,
  `apply-index-promote.test`.

---

## 17. Stage 4.7 — nested ternary / select parity

Дата: **2026-12-13**. Цель: убрать backend-разрыв на вложенном `?:`, который
давал до 42% замедления CIR на skewed selection loop.

### 17.1 Причина

Native Clang scalar ternary codegen (`VisitAbstractConditionalOperator`)
эмитит profile-counter step — мёртвый `zext i1 cond to i64` — до `select`.
CIRGen эмитил `cir.select` без него. Мёртвый zext меняет cost model
SimplifyCFG: с ним средняя ветка вложенного ternary не спекулируется в
select, и сохраняется branch shape, как в native IR. Без него LLVM
складывал три условия в цепочку зависимых `cmov`.

### 17.2 Исправление

- `CIRGenExprScalar`: simple ternary path создаёт `cir.select` и помечает его
  `cir.profile_step`.
- `CIRToLLVMSelectOpLowering`: для select с этим атрибутом эмитит
  `LLVM::ZExtOp` условия в i64 перед select. Остальные select не меняются.
- Регрессионный тест: `clang/test/CIR/CodeGen/ternary-nested.cpp` проверяет,
  что внешние условия остаются `br i1`, а select только один (innermost).

### 17.3 Результаты

`dispatch_cxx_skew_ternary`, 200M, 7 pinned повторов:

| Вариант | Runtime | vs native |
|---|---:|---:|
| native-sep | 0.718 | 1.00x |
| CIR до фикса | 1.019 | 0.70x |
| CIR после фикса | **0.718** | **1.00x** |

То есть фикс убирает ~30% wall-time регрессии CIR и достигает parity;
относительно старого CIR это ускорение в ~1.42x на этом цикле.
`branchy_select` (1B итераций, C) остаётся parity 2.874/2.874.
Production compression остался в пределах WSL2 timing noise; структурных регрессий нет.

### 17.4 Проверка

- Полный CIR lit-suite: 1613 тестов, 1550 passed, 62 unsupported,
  1 expectedly failed.
- Main harness: 100/100.
- Production devirt-only: 3/3 pass, runtime parity.
- Новые тесты: `ternary-nested.cpp`; benchmark `branchy-select` и
  `dispatch_cxx_skew_ternary`.

---

## 18. Stage 4.8 — branch vs select profitability

Дата: **2026-12-13**. После фикса nested ternary нужно было проверить, не
является ли branch shape универсально лучше. Оказалось — нет.

### 18.1 Benchmark

- `branchy_select` — вложенный ternary 90/7/2/1, 1B итераций;
- `select_friendly` — short-circuit условие
  `b < 90 || (b < 97 && (b & 1))`, 1B итераций.

Оба используют одни и те же target flags, что и native driver
(`-vectorize-loops`, `-vectorize-slp`, target CPU).

### 18.2 Результаты (pinned)

| Benchmark | native | CIR | vs native |
|---|---:|---:|---:|
| branchy_select | 2.874 | 2.874 | 1.00x |
| select_friendly | 3.276 | **2.925** | **1.12x** |

`select_friendly` — новый CIR-specific runtime win: native lowering выбирает
ветки, CIR оставляет select/cmov, и на data-dependent условии branchless форма
избегает mispredictions.

Nested ternary — противоположный случай: skewed данные, branches native
лучше; после 4.7 CIR их и использует (parity).

### 18.3 Вывод

- Нельзя глобально предпочитать branch или select: направление зависит от
  предсказуемости условия.
- Текущий default уже даёт оба выигрыша: nested ternary → branches,
  short-circuit logical → selects.
- Следующий шаг — profile-guided shape selection (branch counts или
  `__builtin_expect`), а не ещё один глобальный lowering switch.

### 18.4 Проверка

- `select_friendly`: 9 pinned повторов, byte-exact output, 1.12x.
- `branchy_select`: parity.
- Полный CIR lit-suite остаётся зелёным; production 3/3 pass.
- Обновлены `PERFORMANCE.md`, `scale/README.md`, `manifest.tsv`.

---

## 19. Stage 5 — standalone `cir-lto` driver, cache and parallel backend

Дата: **2026-12-13**. Завершение productization: pipeline больше не требует
Python harness, у него есть отдельный бинарь, кеш и параллельные per-module
стадии.

### 19.1 Что добавлено

Новый tool `clang/tools/cir-lto` (бинарь `build/bin/cir-lto`):

- вход — список `.cir` модулей;
- стадии: summary → initial index → apply → re-summary/re-index →
  opt-in import/inline → post index/apply → internalize → cleanup →
  emit object → link;
- per-module стадии (summary, apply, import/inline, internalize, cleanup,
  emit) идут параллельно (`--jobs`);
- content-addressed cache для summaries и объектов
  (`--cache-dir`, `--no-cache`);
- JSON-отчёт (`--report`) с cache hits/misses и стадиями;
- инструменты `clang`, `cir-opt`, `cir-lto-index` ищутся рядом с бинарём,
  пути можно переопределить;
- опции соответствуют harness: `--import`, `--import-mode`,
  `--profile`, `--promote-virtual`, пороги, `--clang-arg`, `--link-arg`.

Добавлены:
- `clang/tools/cir-lto/{CMakeLists.txt,cir-lto.cpp}`;
- регистрация в `clang/tools/CMakeLists.txt` и lit tools;
- тест `clang/test/CIR/Tools/cir-lto.c` (2 CIR-модуля, import/inline,
  parallel jobs, cache hit, запуск бинаря).

### 19.2 Проверка

- `cir-lto` на `dep.cir` + `main.cir`: import `add`, inline, link, вывод `5`.
- Второй запуск с тем же cache: `summary_hits=8, summary_misses=0,
  object_hits=2, object_misses=0`, `--jobs 2`.
- Полный CIR lit-suite: 1615 тестов, 1552 passed, 62 unsupported,
  1 expectedly failed.
- Main harness: 100/100.

### 19.3 Осталось

- `cir-lto` принимает CIR, а не исходники, и не занимается include/target
  flag discovery — это остаётся у harness/clang driver.
- Импорт остаётся детерминированным per-index, без lazy per-function
  materialization из bitcode.
- C++ vtable promotion остаётся opt-in и требует профиля для multi-target.

### 19.4 Hidden visibility / internalization

Добавлен флаг `--hidden-visibility` в scale harness (добавляет
`-fvisibility=hidden` и к native, и к CIR сборке). Прогон production:

| Программа | internalized f/g | `.text` CIR | Runtime |
|---|---:|---:|---:|
| bzip2 | 17 / 24 | 91.5 KiB | 1.000x |
| zlib | 68 / 2 | 65.1 KiB | 1.000x |
| lz4 | 34 / 4 | 193.8 KiB | 1.000x |

Все три проходят с byte-identical output. Первый прогон упал на линковке:
index интернализовал `main`. Исправлено в `cir-lto-index` —
`addInternalizeCandidate` пропускает `main`/`_main`/`wmain`. Регрессионный
тест: `clang/test/CIR/Tools/cir-lto-index-internalize-entry.test`.

Итог productization:
- standalone `cir-lto` driver;
- parallel per-module stages;
- content-addressed summary/object cache;
- production internalization variant;
- всё проверено lit-тестами и byte-identical output.

Остались необязательные расширения: lazy per-function materialization,
clang-driver флаги (`-fclangir-lto`), object-section summaries, profile-guided
branch/select и более точный import cost model.

---

## 20. Stage 5.1 — benchmark selection: direct cross-TU call pipeline

Дата: **2026-12-13**. Ответ на вопрос «почему нет runtime-прироста»:
compression — неподходящая нагрузка. Добавлен benchmark, который изолирует
канонический ThinLTO-случай.

### 20.1 Benchmark

`call-pipeline` (6 TU): `engine.c` в горячем цикле на 1B итераций вызывает
четыре крошечные функции `stage1..stage4`, каждая в отдельной TU. Native
separate не может их заинлайнить; native LTO может; CIR import/inline тоже.

### 20.2 Результаты (pinned 9)

| Вариант | Runtime | vs native-sep |
|---|---:|---:|
| native-sep | 4.780 | 1.00x |
| native-LTO (PIC) | 1.972 | 2.45x |
| CIR import + inline | **1.922** | **2.49x** |

CIR на уровне native LTO (parity по best-case, ~1.03x по медиане), объект 389 B vs 644 B. Импортированы
все 4 стадии.

### 20.3 Вывод

- ThinLTO-выигрыш полностью определяется наличием hot cross-module calls.
- Compression-нагрузки имеют ~0 native-LTO headroom, поэтому parity там —
  корректный результат, а не отсутствие оптимизации.
- Новые бенчмарки надо отбирать по измеренному native-LTO headroom (≥2–3%),
  а не по размеру/известности программы.
- `programs-pipeline.json`, `benchmarks/call-pipeline/`, обновлены
  `PERFORMANCE.md`, `scale/README.md`, `manifest.tsv`.

### 20.4 Проверка

- `call_pipeline`: pass, byte-exact output, 2.49x.
- Полный CIR lit-suite: 1615 тестов, 1552 passed.
- Main harness: 100/100.

---

## 21. Stage 5.2 — benchmark selection: medium cross-TU pipeline

Дата: **2026-12-13**. Проверка, что выигрыш import не объясняется
constant folding на цепочке однострочных функций.

### 21.1 Benchmark

`call-pipeline-medium` (6 TU): та же схема, что `call_pipeline`, но каждая
`stage1..stage4` — реальное hash-mixing преобразование (несколько сдвигов,
xor и умножений). Closure для импорта — около 115 CIR ops, то есть заметно
больше одной строки, но всё ещё в пределах profit-порога. 500M итераций.

### 21.2 Результаты

Сначала harness показал сильный дрейф между отдельными запусками (один и тот
же native baseline менялся с 2.7 до 7.1 с), поэтому все четыре бинарника были
замерены interleaved на одном pinned CPU, по 9 раундов:

| Вариант | Runtime | vs native-sep |
|---|---:|---:|
| native-sep | 2.912 | 1.00x |
| native-LTO (PIC) | 2.047 | 1.42x |
| CIR devirt-only | 2.826 | 1.03x |
| CIR import + inline | **2.051** | **1.42x** |

CIR import отстаёт от native LTO на 0.15% (2.051 vs 2.047), а hot loop
дизассемблируется инструкция-в-инструкцию идентично LTO. Отдельные harness-
запуски дают 1.31x для CIR import и 1.3225x для native LTO (`run_native_lto.py`,
2.6733 vs 2.0214) — абсолютные числа плавают между frequency bins WSL2.
Object text: native objects 709 B, native LTO combined 817 B, CIR после
import 432 B.

### 21.3 Вывод

- Import/inline восстанавливает LTO-оптимизацию не только на тривиальных
  call chains, но и на телах с реальной арифметикой.
- Основной прирост по-прежнему определяется native-LTO headroom workload'а,
  а не размером программы.
- При сравнении CIR с LTO на WSL2 нельзя полагаться на числа из разных
  запусков harness: нужен interleaved-замер или одинаковые условия.

### 21.4 Проверка

- `call_pipeline_medium`: pass, byte-exact output; 1.42x interleaved /
  1.31x in the full pipeline-suite run.
- Обновлены `programs-pipeline.json`, `benchmarks/call-pipeline-medium/`,
  `PERFORMANCE.md`, `scale/README.md`, `manifest.tsv`, `clangir-research/README.md`.

---

## 22. Stage 5.3 — Lua profile-guided import: negative result and visibility bug

Дата: **2026-12-14**. Проверка profit model на Lua (33 TU, ~9% native-LTO
headroom). Профиль снят gprof-сборкой native Lua на том же workload:
219 функций с call counts, `profiles/lua.json`.

### 22.1 Почему Lua не подходит для call-count модели

Горячая работа идёт внутри одного вызова `luaV_execute`: gprof показывает
для него **1 call** и 100% samples. Хелперы (`luaH_finishset` и т.п.) имеют
100k вызовов только на этапе построения таблицы, а не в 100M-итерационном
цикле. Поэтому profile hotness выбирает не те roots.

### 22.2 Результаты

| Вариант | Imports | `.text` | Runtime | vs native-sep |
|---|---:|---:|---:|---:|
| native-sep | — | 233.6 KiB | 1.123 | 1.00x |
| CIR devirt-only | 0 | 203.3 KiB | 1.173 | 0.96x |
| CIR profile import, min-calls 1000, hot threshold 300 | 18 | 3.34x native | 1.325 | 0.89x |
| CIR profile import, только самый горячий root | 14 | 3.33x native | 1.173 | 0.96x |

Импорт `luaH_finishset` тянет closure из `luaH_newkey`/resize (14 функций)
и не меняет горячий цикл. Полный статический import ещё хуже: 222 импорта,
4.3x `.text`, 0.68x runtime. Lua остаётся вне pass/fail gate.

### 22.3 Найденный баг: hidden visibility у internal-клона

Широкий import сначала падал в `emit_obj`:
`LLVM ERROR: local linkage requires default visibility`. Причина:
`cir-import-index` ставил клонам internal linkage и private symbol
visibility, но сохранял исходный `global_visibility = hidden`. LLVM не
принимает local linkage с non-default visibility. Исправление: сбрасывать
`global_visibility` в `Default` для клонируемых функций и глобалов. Добавлен
регрессионный тест `clang/test/CIR/Transforms/import-visibility.test`
(import hidden-функции + `-emit-obj`). После фикса широкий import проходит
и даёт приведённые выше цифры.

### 22.4 Вывод

- Call-count профиль не подходит интерпретаторам с одним долгоживущим
  dispatch-циклом; нужен self-time/call-site heat и учёт стоимости closure.
- Lua подтверждает: native-LTO headroom сам по себе не гарантирует, что
  import его реализует.
- Обновлены `PERFORMANCE.md`, `scale/README.md`; добавлен `profiles/lua.json`.

### 22.5 Проверка

- `import-visibility.test`: pass.
- Lua profile import: pass после фикса, byte-exact output.
- Полный CIR lit-suite после изменения import pass: **1616 тестов, 0
  неожиданных падений**.
- Main harness: **100/100 (A)**, критических падений нет.

---

## 23. Stage 5.4 — native-ThinLTO-style launch: `clang -fclangir-lto`

Дата: **2026-12-14**. Удобный запуск всего pipeline через clang driver
аналогично `clang -flto=thin`, и перевод всех скриптов на него.

### 23.1 Интерфейс

```bash
# per-TU CIR bytecode
build/bin/clang -O2 -fclangir-lto -c a.c -o a.o
build/bin/clang -O2 -fclangir-lto -c b.c -o b.o
# link через весь cross-module pipeline
build/bin/clang -O2 -fclangir-lto -fclangir-lto-import a.o b.o -o prog
# или одной командой из исходников
build/bin/clang -O2 -fclangir-lto -fclangir-lto-import a.c b.c -lm -o prog
```

Опции (Options.td): `-fclangir-lto`, `-fclangir-lto=thin`,
`-fclangir-lto-import`, `-fclangir-lto-profile=`, `-fclangir-lto-out-dir=`,
`-fclangir-lto-report=`, `-fclangir-lto-jobs=`,
`-fclangir-lto-cache-dir=`, `-fclangir-lto-no-cache`,
`-Xclangir-lto <arg>`. Неверный `-fclangir-lto=full` диагностируется.

### 23.2 Как устроено

- **Compile**: `ConstructPhaseAction` для `-fclangir-lto` выпускает
  `CompileJobAction(..., TY_CIRBC)`; `Clang.cpp` добавляет `-fclangir`;
  cc1 получает `-emit-cir-bc`. При `-c` без `-o` выходной файл получает
  суффикс `.o` (как native LTO).
- **Backend/Assemble** для CIRBC/TY_CIR пропускаются — модуль уже в форме
  для link. Входы `.cir`/`.cirbc` и `.o` с MLIR bytecode распознаются в
  link.
- **Link (GNU/ELF)**: `Gnu.cpp` создаёт pre-link команду
  `cir-lto --emit-objects-only --object-output ... --out-dir ... --cleanup`,
  передаёт clang-флаги кодегена (`--target`, `-O`, PIC/PIE, debug,
  vectorize, stack protector, cf-protection, math/FP, exceptions/RTTI) через
  `--clang-flag`; временные оптимизированные объекты подменяют CIR-входы в
  обычном linker job. Compile/include/target/link-флаги остаются обычными
  clang-флагами.
- **`cir-lto`**: новые `--emit-objects-only`, `--object-output`, `--cleanup`,
  `--clang-flag`; финальный объект теперь lowering'ится через `clang
  -fclangir -c final.cir` (driver defaults, vectorize/uwtable/etc.), а не
  через `-cc1 -emit-obj`; `--inlining-threshold=-1` означает
  неограниченный `--inline`.

### 23.3 Скрипты переписаны

- `experiments/cir-lto/scale/run_scale.py`: CIR compile через
  `clang -O2 ... -fclangir-lto -c`; pipeline+link одним
  `clang -fclangir-lto` с `-fclangir-lto-out-dir`/`-report`; harness читает
  артефакты драйвера (summaries/index/apply/import/internalize/final/objects)
  и считает прежние метрики. `discover_target_flags` больше не нужен:
  target/codegen флаги обрабатывает driver.
- `experiments/cir-lto/harness/run_experiment.py`: компиляция через
  `clang -O2 -fclangir-lto -S` (текстовый CIR), summary/bottleneck/determinism
  проверки сохранены; pipeline+link идёт одним `clang -fclangir-lto` с native
  `main.o`, после чего артефакты драйвера копируются в раскладку grader'а.
  Результат: **100/100 (A)**, кэш на втором запуске 5/5 hits.
- `run_native_lto.py` остаётся native-эталоном (LLVMgold.so в сборке нет,
  `clang -flto=thin` link не работает; manual llvm-link/opt/llc сохранён).

### 23.4 Проверки

- Новые тесты: `clang/test/CIR/Driver/fclangir-lto.c`,
  `fclangir-lto-run.c` (compile/link/run, import report, `=thin`, `-O0`,
  invalid value).
- Полный CIR lit-suite: **1618 тестов, 0 неожиданных падений**.
- Main harness: **100/100 (A)**.
- Scale:
  - `call_pipeline` (3 repeats): pass, 2.46x vs native-sep;
  - `call_pipeline_medium` (3 repeats): pass, 1.33x;
  - `lz4` (hidden visibility): pass, 1.00x, internalized 34 funcs, text
    198.0 KiB vs native 212.2 KiB;
  - `dispatch_c` (profile import): pass, 1.03x;
  - `dispatch_cxx_iface` (promote+import): pass, parity, 1 promoted site.
- Замечание по code size: новый lowering через clang driver добавляет
  стандартные unwind-таблицы (`.eh_frame`), поэтому CIR object text теперь
  сравним с native (например `call_pipeline`: 709 B CIR vs 644 B native);
  старые числа 389/432 B были меньше из-за отсутствия `.eh_frame` в
  `-cc1 -emit-obj`.

---

## 24. Stage 5.5 — расширенный набор бенчмарков и вывод «CIR vs LLVM IR»

Дата: **2026-12-17**. Добавлены 6 новых MiBench программ
(`programs-mibench-extra.json`, 61 TU): `adpcm` (2 TU, 26 MiB PCM),
`patricia` (2 TU), `qsort` (1 TU), `dijkstra` (1 TU), `gsm` (23 TU, audio) и
`jpeg_cjpeg` (32 TU, 333 indirect calls). В `run_scale.py`/`run_native_lto.py`
добавлена поддержка статических входных файлов (`stdin`/`input_files`
копируются в `run/`, non-zero `expected_exit_code` учитывается в timing).

### 24.1 Новые замеры

Interleaved, 7 раундов, pinned CPU:

| Program | TUs | native sep | native LTO | CIR devirt | CIR import | imports | CIR text |
|---|---:|---:|---:|---:|---:|---:|---:|
| adpcm | 2 | 0.1059 | 0.1041 (1.017x) | 0.1058 (1.001x) | 0.1051 (1.008x) | 0 | 1586 B |
| patricia | 2 | 0.0495 | 0.0489 (1.013x) | 0.0493 (1.004x) | 0.0497 (0.996x) | 0 | 1832 B |
| qsort | 1 | 0.0291 | 0.0294 (0.993x) | 0.0293 (0.995x) | 0.0292 (0.999x) | 0 | 795 B |
| dijkstra | 1 | 0.0193 | 0.0193 (1.001x) | 0.0193 (1.002x) | 0.0192 (1.005x) | 0 | 1778 B |
| gsm | 23 | 0.0760 | 0.0752 (1.011x) | 0.0758 (1.002x) | 0.0756 (1.004x) | 2 | 60232 -> 60425 B |
| jpeg_cjpeg | 32 | 0.0100 | 0.0102 (0.977x) | 0.0101 (0.989x) | 0.0099 (1.009x) | 36 | 96371 -> 119803 B |

`jpeg_cjpeg` import: 36 функций, indirect edges 333 -> 662, `.text` +24%,
runtime без выигрыша — over-import на callback-heavy коде. Новые MiBench
программы в целом parity с native; native-LTO headroom ~0.

Свежие контрольные замеры:
- production (3 repeats): bzip2/zlib/lz4 1.00x к native sep; native LTO
  0.972/1.000/1.000; CIR text 98.0/91.0/213.6 KiB vs native 99.7/90.7/217.3;
- dispatch_c (5 repeats, profile import): 1.619 s vs native 1.619 s, LTO
  1.619 s (1.00x; прежние 1.03x best-case были в пределах шума);
- dispatch_cxx_iface (interleaved 1B calls): native sep 2.337, native LTO
  **1.846** (1.266x), CIR promote+import 2.293 (1.019x vs sep, **0.805x vs
  LTO**); LLVM LTO инлайнит `run_iface` в `main`, CIR нет;
- select_friendly: native sep 3.273, native LTO 3.223, CIR **2.872**
  (1.14x к sep, 1.12x к LTO); branchy_select — parity;
- MiBench basicmath/fft/blowfish/bitcount — parity (1.00x), native LTO ~1.00;
- Lua (3 repeats): native 1.118, LTO 1.118, CIR devirt 1.174 (0.957x к
  native, ~5% backend slower).

### 24.2 Найденный и исправленный баг ABI-проверки

`jpeg_cjpeg` упал на `cir-lto-index: ABI mismatch: record layout for
'savable_state' differs` между `jchuff.c` и `jdhuff.c`. В каждом файле
`typedef struct {...} savable_state;` с разным layout — это file-local типы,
а не общий ABI. `verifyModuleCompatibility` сравнивал все named records по
имени. Исправление: `parseSummary` строит граф типов и добавляет в
`recordLayouts` только записи, достижимые из сигнатур externally visible
функций/глобалов. Тест `cir-lto-index-linkage.test` обновлён (Pair теперь
в внешней сигнатуре), добавлен регрессионный тест
`clang/test/CIR/Tools/cir-lto-index-local-record.test`. После фикса
`jpeg_cjpeg` проходит (pass, 333 indirect calls).

### 24.3 Вывод: что реально даёт прирост относительно LLVM IR

1. **Единственный подтверждённый CIR-специфичный runtime-выигрыш над
   LLVM IR/LTO — branchless lowering условий.** `select_friendly` (случайное
   short-circuit условие) 1.14x к native LLVM IR и 1.12x к native LLVM LTO
   за счёт `select/cmov` вместо mispredicted branches. Это выбор формы
   lowering, а не cross-module оптимизация; на skewed ternary
   (`branchy_select`, `dispatch_cxx_skew_ternary`) нужны branches, и после
   `cir.profile_step` там parity.
2. **Import/inline горячих cross-TU direct calls даёт большой выигрыш к
   native separate LLVM IR, но лишь повторяет LLVM LTO:** `call_pipeline`
   2.49x, `call_pipeline_medium` 1.42x к native separate; native LLVM LTO
   соответственно ~2.43x/1.42x, CIR import ~0.998–1.03x от LTO. То есть
   закрывается разрыв separate compilation, но преимущества над LLVM LTO нет.
3. **Devirtualization exact table + switch + inline** доводит `dispatch_c` до
   parity с LLVM LTO (indirect 1 -> 0, 8 handlers inline), но не быстрее;
   без inline multi-target devirt — регрессия 0.83–0.87x.
4. **C++ closed-world virtual promotion** даёт ~2% к separate, но native LLVM
   LTO в `dispatch_cxx_iface` быстрее на 27% за счёт cross-TU inlining
   `run_iface`; CIR promotion оставляет guard на каждой итерации. Кандидат
   на доработку import/inlining политики.
5. **Ternary `cir.profile_step`** убрал регрессию (0.70x -> parity), а не дал
   выигрыш.
6. **Internalization/cleanup** уменьшает `.text` (hidden production:
   bzip2/zlib/lz4 91.5/65.1/193.8 KiB), runtime neutral — выигрыш только по
   размеру кода.

Итог: cross-module CIR-оптимизации — рабочая альтернатива ThinLTO-классу,
которая восстанавливает потери separate compilation, но пока не превосходит
native LLVM ThinLTO. Единственное место, где ClangIR реально быстрее LLVM IR
на измеренном наборе, — lowering условных выражений (select/cmov против
ветвлений), плюс сокращение кода за счёт internalization. Следующие
CIR-специфичные направления: cost/benefit модель import (избежать JPEG/Lua
bloat) и inlining/virtual promotion уровня LLVM LTO.
