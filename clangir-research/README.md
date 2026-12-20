# ClangIR optimization-opportunity research workspace

Исследование: какие дополнительные сведения ClangIR (CIR) даёт по сравнению с LLVM IR
для поиска оптимизаций, которые можно передать агенту.

Локальная сборка ClangIR: `/home/medicalwealth/llvm-project/build/bin/clang`
(`clang version 24.0.0git`, `-fclangir`, `cir-opt`, `cir-translate`).

## Layout

```
clangir-research/
├── benchmarks/               # скачанные бенчмарки (каждый в своей директории)
│   ├── tsvc/                 # TSVC_2: 138 ядер, 330 циклов, MIT-подобная лицензия
│   ├── polybench/            # PolyBench/C 4.2.1: 30 кернелов, OSU license
│   ├── ptaben/               # SVF Test-Suite: alias/points-to ground truth (AGPL-3.0)
│   ├── mibench/              # MiBench: whole-program C, 735 indirect calls в срезе
│   ├── production/           # bzip2/zlib/lz4 + heavy Lua (Stage 4.2)
│   ├── dispatch-c/           # C callback table benchmark (Stage 4.4b)
│   ├── dispatch-cxx/         # C++ uniform virtual dispatch (Stage 4.4b)
│   ├── dispatch-cxx-iface/   # C++ single-implementation interface (Stage 4.6)
│   ├── dispatch-cxx-skew/    # C++ skewed virtual dispatch (Stage 4.6)
│   ├── branchy-select/       # branch-vs-select parity/profitability (Stages 4.7–4.8)
│   ├── call-pipeline/        # tiny cross-TU stages, ThinLTO headroom (Stage 5.1)
│   ├── call-pipeline-medium/ # medium hash stages, non-trivial import (Stage 5.2)
│   └── manifest.tsv          # сводная таблица: URL, лицензия, статус
├── examples/
│   └── features.c            # restrict / struct / function pointer / align / signedness
├── scripts/
│   ├── ir_stats.py           # статистика функций и операций для CIR и LLVM IR
│   └── run_points_to.sh      # последовательный запуск points-to remarks
├── out/
│   ├── polybench/cir/*.mlir  # текстовый CIR (30 кернелов)
│   ├── polybench/llvm/*.ll   # LLVM IR (O0)
│   ├── ptaben/cir/*.mlir     # CIR для 160 alias-тестов
│   ├── mibench/cir/*.mlir    # CIR для 115 файлов MiBench
│   ├── tsvc_text.cir, tsvc.ll
│   └── examples/*            # CIR/LLVM O0/O2 для features.c
└── notes/
    ├── benchmark-research.md   # отчёт по бенчмаркам
    ├── cir-summary-schema.md   # схема cir-summary v1
    ├── cir-lto-index-schema.md # схема cir-lto-index v1
    ├── cir-thinlto-design.md   # дизайн bottleneck-репортёра и ThinLTO-подобного pipeline
    └── implementation-progress.md # журнал этапов 1–5: apply/import/inline/internalize, clone safety/aliases/COMDAT, scale/production, profit model, dispatch, virtual promotion, ternary parity, branch/select profitability, standalone driver/cache/parallel, метрики, тесты
```

Scale harness живёт в `llvm-project/experiments/cir-lto/scale`:
MiBench (4 программы, 22 TU) + production-набор bzip2/zlib/lz4 (33 TU) +
dispatch-c/dispatch-cxx (9 TU) + heavy Lua stress (33 TU);
runtime/code-size/triage, `--pin-cpu` и reproducible native-LTO baseline
(`run_native_lto.py`). См. `experiments/cir-lto/scale/README.md` и
`PERFORMANCE.md`.

## Quick start

```bash
C=/home/medicalwealth/llvm-project/build/bin/clang
R=/home/medicalwealth/clangir-research

# 1. CIR и LLVM IR для одного файла (текстовый CIR — только через -o -)
$C -fclangir -O0 -emit-cir -o - $R/examples/features.c > /tmp/features.cir
$C -O0 -emit-llvm -S $R/examples/features.c -o /tmp/features.ll

# 2. Points-to remarks (CIR)
/home/medicalwealth/llvm-project/build/bin/cir-opt /tmp/features.cir \
  --remarks-filter=points-to -o /dev/null \
  -pass-pipeline='builtin.module(cir.func(test-cir-points-to))' 2>&1 | grep remark:

# 3. Статистика по корпусу
python3 -I $R/scripts/ir_stats.py CIR $R/out/polybench/cir/*.mlir \
  > /tmp/pb_stats.jsonl
```

## Инструмент: `cir-bottleneck-report` (прототип)

Реализован прямо в `llvm-project` (ветка `thinlto-clangir`). Показывает по
каждой функции узкие места: `analysis_limit`, `points_to_unknown`,
`unresolved_indirect_call`, `external_calls`, `large_function`, а также
пытается разрешить цели косвенных вызовов через типизированные таблицы
функций-указателей.

```bash
C=/home/medicalwealth/llvm-project/build/bin/clang
OPT=/home/medicalwealth/llvm-project/build/bin/cir-opt

$C -fclangir -O0 -emit-cir -o - file.c > file.cir
$OPT file.cir --cir-bottleneck-report -o /dev/null
$OPT file.cir --cir-bottleneck-report='output=report.json' -o /dev/null
```

Пример для таблицы функций-указателей:

```json
{
  "name": "call_it",
  "indirect_calls": 1,
  "resolved_indirect_calls": 1,
  "unresolved_indirect_calls": 0,
  "bottlenecks": ["points_to_unknown"],
  "indirect_targets": ["add", "sub"]
}
```

Тест: `clang/test/CIR/Analysis/bottleneck-report.c` (проходит через `llvm-lit`).

## Инструмент: `cir-emit-summary` (схема `cir-summary` v1)

Per-TU summary для ThinLTO-подобного pipeline: функции и сигнатуры, глобалы и
их инициализаторы, таблица типов с layout'ами, direct/indirect call graph.
Типы хранятся один раз и ссылаются локальными ID (`t0`, `t1`, ...), поэтому
размер остаётся линейным даже для рекурсивных C-структур.

```bash
$C -fclangir -O0 -emit-cir -o - file.c > file.cir
$OPT file.cir --cir-emit-summary -o /dev/null
$OPT file.cir --cir-emit-summary='output=file.summary.json' -o /dev/null
```

Фрагмент:

```json
{
  "schema": "cir-summary",
  "schema_version": 1,
  "call_graph": {
    "direct": [{"caller": "hello", "callee": "printf", "kind": "declaration"}],
    "indirect": [{"caller": "dispatch", "resolved": true, "targets": ["add", "sub"]}]
  },
  "globals": [{"name": "table", "function_targets": ["add", "sub"]}],
  "types": [{"id": "t13", "display": "struct Pair", "kind": "struct"}]
}
```

Проверено на 305 CIR-модулях (PolyBench + PTABen + MiBench): 0 падений.
Summary jpeg занимает 44 КБ (до перехода на type IDs было 7.5 МБ).
Тест: `clang/test/CIR/Analysis/emit-summary.c`.
Схема и правила версионирования:
[notes/cir-summary-schema.md](notes/cir-summary-schema.md).

## Инструмент: `cir-lto-index` (схема `cir-lto-index` v1)

Link-time индекс: читает несколько `cir-summary`, строит общий symbol table и
call graph, разрешает межмодульные косвенные вызовы и выдаёт per-module план.

```bash
$OPT a.cir --cir-emit-summary='output=a.summary.json' -o /dev/null
$OPT b.cir --cir-emit-summary='output=b.summary.json' -o /dev/null
$LTO a.summary.json b.summary.json -o index.json
```

Ключевой сценарий: `b.c` вызывает через `extern op_t table[2]`, определённую в
`a.c`. Summary `b.c` оставляет вызов неразрешённым, но записывает
`global_sources: ["table"]`; индекс находит определение в `a.c`, подставляет
`function_targets` и выдаёт:

```json
{
  "caller": "dispatch",
  "resolved": true,
  "newly_resolved": true,
  "resolution": "cross_module_global",
  "targets": [{"module": "a.summary.json", "name": "add"},
              {"module": "a.summary.json", "name": "sub"}]
}
```

План также содержит `cross_module_direct_calls`, `inline_candidates`,
`import_candidates` (SCC-порядок + бюджет + профиль), `internalize`,
`unresolved_indirect_calls` и `unresolved_external_calls`. Для exact
array-таблиц indirect call получает `ordered_global`/`ordered_targets` в
порядке слотов; это использует `cir-apply-index` для `cir.switch`.
`--import-mode profit` добавляет гейты `--import-max-closure-ops` и (с
профилем) `--import-min-calls`; причины отказа `profit_closure`/`profit_cold`.
Для C++ `--promote-virtual --max-promotion-targets=N` собирает closed-world
кандидатов из `vtable_slots`, фильтрует по сигнатуре без `this` и (с
профилем) оставляет top-N по call count.
Index проверяет ABI-совместимость summary (triple, target ABI, язык,
size/int widths, record layouts), разрешает weak/strong определения и
помечает alias/`available_externally`/comdat. Планы используют стабильные
module IDs вместо абсолютных путей.
Тест: `clang/test/CIR/Tools/cir-lto-index.c`,
`cir-lto-index-linkage.test`, `cir-lto-index-alias.test`,
`cir-lto-index-profile.test`, `cir-lto-index-profit.test`,
`cir-lto-index-virtual.test`.
Схема: [notes/cir-lto-index-schema.md](notes/cir-lto-index-schema.md).
Дизайн pipeline: [notes/cir-thinlto-design.md](notes/cir-thinlto-design.md).

## Преобразования над CIR (этапы 1–5)

Полный журнал с метриками и ограничениями:
[notes/implementation-progress.md](notes/implementation-progress.md).

### `cir-apply-index`

Читает per-module plan и переписывает indirect calls с exact target set:
один target → прямой `cir.call`; несколько targets → цепочка `cir.cmp eq` +
direct calls + `cir.unreachable`, либо (если target загружен из exact
array-таблицы с сохранённым порядком) `cir.switch` по индексу элемента.
Switch важен для callback/dispatch-кода: backend превращает его в jump
table, как native LTO. Опция `max-guarded-targets` не даёт делать
multi-target rewrite, если цели не будут инлайниться (значение 1 — политика
devirt-only по умолчанию в scale harness). Недостающие объявления
материализуются из типа в индексе. Calls с inexact/unresolved targets не
трогаются.

```bash
$OPT module.cir --cir-apply-index='index=index.json module=module stats=apply.json max-guarded-targets=1' -o out.cir
```

Для virtual calls index может выдать `promotion_candidates` (closed-world
кандидаты по vtable slot, с профилем — top-N hot); apply делает guarded
direct call с bitcast `this` и indirect fallback, после чего import/inline
убирает вызов.

Тесты: `clang/test/CIR/Transforms/apply-index.test`,
`apply-index-table.test`, `apply-index-promote.test`.

### `cir-import-index` + CIR inliner

Импортирует функции из `import_candidates`: парсит source CIR, строит
dependency closure, переименовывает internal-символы в
`__cir_import_<module>_<name>`, материализует declarations, перенаправляет
call sites. Затем generic `--inline --symbol-dce` инлайнит клоны.

Для generic inliner добавлен `CIRInlinerInterface` (обработка `cir.return`).
Перед `--inline` нужны `--cir-flatten-cfg` (ранние `return` внутри
`cir.scope`/`cir.if`) и `--cir-goto-solver` (реальные C `goto`/labels);
inliner также отказывается инлайнить vararg/EH callable. Index Stage 4.2
резолвит aliases/available_externally, группирует COMDAT/ODR и блокирует
импорт функций с mutable state/TLS/guarded static/EH/varargs.

```bash
$OPT app.cir --cir-import-index='index=index.json module=app cir-dir=cir stats=import.json' -o imported.cir
$OPT imported.cir --cir-flatten-cfg --cir-goto-solver --inline --symbol-dce -o inlined.cir
```

Тест: `clang/test/CIR/Transforms/import-index.test`.

### `cir-internalize-index`

Применяет `internalize` plan: hidden-функции/глобалы с уникальным
prevailing definition и без cross-module ссылок становятся internal/private;
CIR visibility сбрасывается в default (требование LLVM для local linkage).

```bash
$OPT module.cir --cir-internalize-index='index=index.json module=module stats=internalize.json' -o out.cir
```

Тест: `clang/test/CIR/Transforms/internalize-index.test`.

### `cir-lto` — standalone driver

`cir-lto` принимает CIR-модули и прогоняет весь cross-module pipeline:
summary → index → apply → (opt-in) import/inline → re-index → post-apply →
internalize → cleanup → objects → link. Per-module стадии идут параллельно
(`--jobs`), summary и object-артефакты кешируются content-addressed
(`--cache-dir`, `--no-cache`), пишется JSON-отчёт (`--report`). Инструмент
вызывает `clang`, `cir-opt` и `cir-lto-index` (по умолчанию ищет их рядом с
собой).

```bash
$CIR_LTO a.cir b.cir --out-dir out -o out/bin --import \
  --link-arg -no-pie --jobs 8 --report out/report.json
```

По умолчанию import выключен (devirt-only); для профиля —
`--profile=... --hot-inline-threshold=...`; для virtual promotion —
`--promote-virtual`. Тест: `clang/test/CIR/Tools/cir-lto.c`.

### `clang -fclangir-lto` — запуск как native ThinLTO

Основной удобный способ запуска — флаги clang driver, аналогичные
`clang -flto=thin`:

```bash
# компиляция каждого TU в CIR bytecode (аналог clang -flto=thin -c)
build/bin/clang -O2 -fclangir-lto -c a.c -o a.o
build/bin/clang -O2 -fclangir-lto -c b.c -o b.o
# link через весь cross-module pipeline (аналог clang -flto=thin a.o b.o)
build/bin/clang -O2 -fclangir-lto -fclangir-lto-import a.o b.o -o prog
# или одной командой из исходников
build/bin/clang -O2 -fclangir-lto -fclangir-lto-import a.c b.c -lm -o prog
```

Дополнительные флаги: `-fclangir-lto-profile=<file>`,
`-fclangir-lto-out-dir=<dir>`, `-fclangir-lto-report=<file>`,
`-fclangir-lto-jobs=<n>`, `-fclangir-lto-cache-dir=<dir>`,
`-fclangir-lto-no-cache`, `-Xclangir-lto <arg>` (любая опция `cir-lto`).
Компиляция `-c` даёт MLIR bytecode object; при link драйвер добавляет
pre-link шаг `cir-lto --emit-objects-only`, подменяет CIR-входы на
оптимизированные объекты и выполняет обычный linker job clang. Все
include/target/language/link-флаги обрабатываются самим clang driver.
Тесты: `clang/test/CIR/Driver/fclangir-lto.c`,
`fclangir-lto-run.c`. На этот способ запуска переведены оба harness'а.

## Экспериментальный harness

`/home/medicalwealth/llvm-project/experiments/cir-lto` — corpus из 30 функций
в 5 TU, manifest с ground truth, рубрика (13 критериев, 87 проверок) и
end-to-end harness:

```bash
python3 /home/medicalwealth/llvm-project/experiments/cir-lto/harness/run_experiment.py
```

Pipeline: компиляция через `clang -fclangir-lto -S`, анализ (summaries +
bottleneck), затем один `clang -fclangir-lto` link, который прогоняет
summary → index → apply → import/inline → re-index → post-apply →
internalize → cleanup → objects → link; harness копирует артефакты драйвера
обратно в рабочую раскладку, запускает baseline/optimized и grader.
Поддерживаются `--profile` (profile-guided import) и per-TU
content-addressed кэш (`--cache-dir`, `--no-cache`). Текущий результат:
**100/100 (A)**, runtime checksum `2594305678`, полный CIR lit-suite зелёный.

Scale harness (`experiments/cir-lto/scale/run_scale.py`) прогоняет тот же
pipeline на MiBench (4 программы, 22 TU), production-наборе bzip2/zlib/lz4
(33 TU), dispatch-наборе `dispatch-c`/`dispatch-cxx`/`iface`/`skew` (16 TU)
и pipeline-наборе `call_pipeline`/`call_pipeline_medium` (12 TU).
MiBench: 4/4 pass; bitcount девиртуализует cross-TU function-pointer table и
при пороге 300 импортирует 6 чистых address-taken целей. Production: 3/3
pass, сжатые потоки byte-identical по 32 MiB; default — devirt-only
(single-target), import opt-in. Dispatch-c: exact 8-slot table, profit import
всех 8 handlers даёт switch + inline, убирает 16% регрессии относительно
switch без inline и достигает уровня native LTO (best-case ~3% ниже native
separate).

Stage 4.3 — performance attribution (`scale/PERFORMANCE.md`): native LTO,
CIR devirt-only, full import и profile-guided import на 32 MiB. Stage 4.4a
сделал devirt-only дефолтом, import — opt-in, и добавил profit model
(closure ≤ 200 ops, profile calls ≥ 1000, clone-safety). Stage 4.4b показал,
почему multi-target devirt без inline — pessimization (guarded chain 0.83x,
switch 0.87x), и где реальный выигрыш: switch + inlined handlers (уровень
native LTO, best-case ~3% ниже native separate). Stage 4.5 нашёл причину
lz4-разрыва: CIR `-cc1` не получал `-fgnuc-version=4.2.1`, из-за чего
`__GNUC__`-gated `always_inline` в lz4 не работал; после проброса driver
target/language flags lz4 достиг parity, а native LTO на compression
нейтрален.

Stage 4.6 закрыл C++ vtable gap: summary пишет `vtable_slots` и virtual call
facts, index с `--promote-virtual` выбирает closed-world кандидатов (top-N
по профилю), apply делает guarded direct call с indirect fallback, import
инлайнит цель. `dispatch-cxx-iface` (одна реализация, 1B вызовов): native
2.373 с, CIR promote+inline 2.323 с = **1.022x**, `.text` 347 B vs 528 B.
Uniform 4-классовый promotion с 5-arm chain — 0.97x, skew top-1 — parity:
indirect predictor уже хорошо предсказывает доминирующую цель.

Stage 4.7 закрыл найденный побочно backend gap: native Clang эмитит мёртвый
`zext i1 cond to i64` (profile-counter step) в scalar ternary codegen, CIR —
нет. Без него SimplifyCFG спекулировал среднюю ветку в select, получалась
цепочка `cmov`. Теперь simple ternary select помечается
`cir.profile_step`, а DirectToLLVM эмитит тот же zext. `dispatch_cxx_skew_ternary`
(200M): CIR до фикса 1.019 с vs native 0.718 с (0.70x), после — **0.718 с,
parity**; то есть убрано ~30% CIR-регрессии (1.42x к старому CIR). Production
compression остался в пределах WSL2 timing noise.

Stage 4.8 показал, что branch shape не всегда лучше. На `select_friendly`
(short-circuit `b < 90 || (b < 97 && b&1)`, 1B итераций) native выбирает
ветки, CIR оставляет select/cmov: **3.276 с native vs 2.925 с CIR = 1.12x**.
Nested skewed ternary — обратный случай, где 4.7 вернул branches. Вывод:
нужен profile-guided branch/select choice, а не глобальное предпочтение.

Stage 5 завершил productization: standalone `cir-lto` принимает CIR-модули и
сам прогоняет summary/index/apply/import/inline/internalize/cleanup/objects/
link. Per-module стадии параллельны (`--jobs`), summaries и объекты
кешируются content-addressed (`--cache-dir`), есть JSON-отчёт. Второй запуск
с тем же кешем: `summary_misses=0`, `object_hits=2`; тест
`clang/test/CIR/Tools/cir-lto.c`. Добавлен production-вариант с
`-fvisibility=hidden`: bzip2/zlib/lz4 интернализуют 17/68/34 функций,
`.text` 91.5/65.1/193.8 KiB, output byte-identical, runtime parity. Index
больше не интернализует `main`; тест
`cir-lto-index-internalize-entry.test`.

Ключевое подтверждение ThinLTO-выигрыша: `call_pipeline` — четыре крошечные
cross-TU стадии в hot loop. Native separate 4.78 с, native LTO 1.97 с, CIR
import+inline **1.92 с = 2.49x к native separate, на уровне native LTO**.
Compression такого headroom не имеет, поэтому там parity.

Добавлен `call_pipeline_medium` — та же шести-TU схема, но каждая стадия
делает реальное hash-mixing преобразование (~115 CIR ops в closure). Native
LTO сохраняет **1.42x** к separate, CIR import+inline даёт **1.42x** и
отстаёт от LTO на 0.15% при interleaved-замере; hot loop дизассемблируется
идентично. Это показывает, что import выигрывает не только на цепочках
однострочных функций, но и на нетривиальных телах.

Lua profile-guided import (Stage 5.3) дал отрицательный результат: горячая
работа идёт внутри одного `luaV_execute`, gprof видит 1 call, а горячие по
call-count хелперы — это setup-фаза. Даже импорт только самого горячего
root даёт 3.33x `.text` при 0.96x runtime. Попутно найден и исправлен баг:
импортированные клоны сохраняли hidden visibility при internal linkage, из-за
чего LLVM падал в `convertFunctionSignatures`; добавлен
`clang/test/CIR/Transforms/import-visibility.test`.

Stage 5.4 добавил native-ThinLTO-подобный запуск: `clang -fclangir-lto`
(и `=thin`) компилирует TU в CIR bytecode и на link выполняет весь pipeline
через pre-link `cir-lto`, подменяя CIR-входы оптимизированными объектами
перед обычным linker job. Поддерживаются `-fclangir-lto-import`,
`-fclangir-lto-profile=`, `-fclangir-lto-out-dir=`, `-fclangir-lto-report=`,
`-fclangir-lto-jobs=`, `-fclangir-lto-cache-dir=`, `-fclangir-lto-no-cache`
и `-Xclangir-lto <arg>`. `run_scale.py` и `run_experiment.py` переписаны на
этот запуск; оба дают прежние результаты (harness 100/100 A). Новые тесты:
`clang/test/CIR/Driver/fclangir-lto.c`, `fclangir-lto-run.c`.

Stage 5.5 расширил набор бенчмарков: добавлены `adpcm`, `patricia`,
`qsort`, `dijkstra`, `gsm`, `jpeg_cjpeg` (6 MiBench-программ, 61 TU) и
сделаны замеры native sep / native LTO / CIR devirt / CIR import. На новых
программах parity (native-LTO headroom ~0); import на JPEG импортирует 36
функций, удваивает indirect edges 333→662 и растит `.text` на 24% без
выигрыша. Также исправлен false-positive ABI mismatch для file-local typedef
(`savable_state` в jpeg). Вывод по оптимизациям над LLVM IR: единственный
подтверждённый CIR-специфичный runtime-выигрыш — `select/cmov` lowering на
непредсказуемых условиях (`select_friendly` 1.14x к native IR, 1.12x к
native LTO); cross-module import/inline даёт 1.42–2.49x к separate
compilation, но лишь повторяет native LLVM LTO; `dispatch_c` — parity с LTO;
C++ virtual promotion (1.02x к sep) проигрывает LLVM LTO (0.805x), где LLVM
инлайнит `run_iface`; internalization уменьшает `.text`, но runtime neutral.
Подробности — в `experiments/cir-lto/scale/PERFORMANCE.md` и
`notes/implementation-progress.md` §24.

Этапы 0–5 (bottleneck-report/summary/lto-index, apply/import/inliner/
internalize, ABI/linkage/internalization, profile, module IDs, кэш, scale
harness, clone safety/aliases/COMDAT, performance attribution, profit model,
dispatch benchmarks, backend parity) живут прямо в `llvm-project` в ветке
`thinlto-clangir`. Ранний снапшот Phase 0 в виде отдельного патча удалён,
чтобы не дублировать код; подробности — в
[notes/implementation-progress.md](notes/implementation-progress.md).

## Важные технические заметки

- `clang -fclangir -emit-cir -o file.cir` пишет **MLIR bytecode**, а не текст.
  Для текста: `-o -` или `cir-opt file.cir -o file.mlir`.
- CIR-анализы выводят результаты как **remarks**; нужен `--remarks-filter=points-to`.
- `test-cir-alias-analysis` требует ручных `test.ptr`-аннотаций и для реального CIR
  «из коробки» не работает; используйте points-to remarks или свой pass-драйвер.
- Текущий `cir::PointsToAnalysis`: только `cir.alloca`, flow-insensitive,
  лимиты 5000 операций / 100 объектов / 32 визита. На больших функциях и на
  указателях из аргументов/глобалов выдаёт `unknown`.
- Для импорта/inline CIR эмитится с `-O2`: на `-O0` CIRGen помечает все
  функции `optnone/no_inline`, и честный `__attribute__((noinline))` нельзя
  отличить от режимного атрибута.
- `cir-lto-index` принимает `--profile` с call counts и `--import-budget`;
  планы ссылаются на стабильные module IDs (`arith`, `support`, ...).

## Статус корпуса

| Набор | Компиляция в CIR | Роль |
|---|---|---|
| TSVC_2 | 1/1 файл, 158 функций | циклы, зависимости, restrict, векторизация |
| PolyBench 4.2.1 | 30/30 кернелов | memory access, alignment, loop transforms |
| PTABen | 813/849 (95.8%) | aliasing, points-to, indirect calls (ground truth) |
| MiBench | 115/122 (94.3%) | whole-program, 735 indirect calls, memory patterns |

Подробности, цифры и методика сравнения: [notes/benchmark-research.md](notes/benchmark-research.md).
