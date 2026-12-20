# CIR: инструмент поиска узких мест и ThinLTO-подобный pipeline

Дата: 2026-12-12. База: `llvm-project` с ClangIR 24.0.0git, локальная сборка `build/`.

## 1. Постановка

Нужен инструмент, который **показывает узкие места в CIR** — места, где оптимизация
блокируется или где высокоуровневая информация CIR ещё не используется. Идея
«ThinLTO, но на ClangIR» означает:

1. на этапе компиляции каждой TU снимать **summary** (типизированные сигнатуры,
   call graph, цели косвенных вызовов, эффекты памяти, escaped-объекты);
2. на этапе линковки строить **общий индекс** и принимать межмодульные решения
   (devirtualization, indirect-call promotion, cross-module alias/escape,
   inlining);
3. применять решения либо к CIR (импорт/инлайнинг тел), либо передавать их в
   LLVM в виде метаданных/атрибутов.

Важно разделять две вещи:

- **узкие места кода** (где оптимизация не делается из-за unknown alias,
  неразрешённого indirect call, внешних вызовов, лимитов анализа) — это то, что
  показывает `cir-bottleneck-report`;
- **производительность самой компиляции CIR** (compile-time/память) — это
  отдельная задача, здесь не рассматривается.

## 2. Что уже есть в дереве

| Компонент | Состояние |
|---|---|
| `-fclangir`, `-emit-cir`, `-emit-cir-bc` | есть; CIR можно эмитировать текстом и bytecode |
| `cir-opt` | есть; пассы и анализы CIR |
| `cir-translate` | есть; CIR ↔ LLVM IR |
| `cir-offload-merge -combine` | умеет упаковывать host/device CIR в offload-контейнер, но **не** линкует произвольные модули и символы |
| `MLIRCIRAnalysis` | basic alias analysis, points-to (только `cir.alloca`), function-exit, constant folding |
| Summary/index/LTO | **отсутствует** |
| Общий MLIR-линкер модулей | в сборке нет `mlir-link`; `mlir::Linker` для LLVM-модулей не подходит |

Вывод: строить «ThinLTO на CIR» с нуля — большой проект. Разумный путь — сначала
summary + индекс + отчёт, затем точечный импорт/инлайнинг.

## 3. Phase 0 (реализовано): `cir-bottleneck-report`

### 3.1 Что делает

Пасс `cir-bottleneck-report` (`mlir::ModuleOp`) сканирует CIR-модуль и выдаёт JSON:

- по каждой функции: размер, циклы, `if`, `alloca`, `load/store`, `ptr_stride`,
  `get_member`/`get_element`, прямые/косвенные/внешние вызовы, points-to
  статистику;
- список «узких мест»;
- для косвенных вызовов — попытка разрешить цели через типизированные
  function-pointer таблицы;
- `score` и `severity` для ранжирования.

Файлы:

- `clang/lib/CIR/Dialect/Analysis/CIRBottleneckReport.cpp`
- `clang/include/clang/CIR/Dialect/Passes.td` (`CIRBottleneckReport`)
- регистрация в `clang/tools/cir-opt/cir-opt.cpp`
- тест: `clang/test/CIR/Analysis/bottleneck-report.c`

### 3.2 Использование

```bash
C=/home/medicalwealth/llvm-project/build/bin/clang
OPT=/home/medicalwealth/llvm-project/build/bin/cir-opt

$C -fclangir -O0 -emit-cir -o - file.c > file.cir
$OPT file.cir --cir-bottleneck-report -o /dev/null

# в файл
$OPT file.cir --cir-bottleneck-report='output=report.json' -o /dev/null

# изменить порог лимита points-to / «крупной» функции
$OPT file.cir --cir-bottleneck-report='max-function-ops=2000 large-function-ops=500' \
  -o /dev/null
```

### 3.3 Категории узких мест

| Категория | Условие | Что означает |
|---|---|---|
| `analysis_limit` | `ops > max-function-ops` | points-to анализ сдаётся, все указатели unknown |
| `points_to_unknown` | ≥50% загруженных указателей с unknown-множеством | данные из аргументов/глобалов/malloc/вызовов |
| `unresolved_indirect_call` | `cir.call %f`, цели не разрешены | нужен cross-module анализ или promotion |
| `external_calls` | вызов объявления без тела | неизвестные эффекты, барьер оптимизации |
| `large_function` | `ops >= large-function-ops` | кандидат на декомпозицию/инлайнинг-эвристики |

### 3.4 Как разрешаются косвенные вызовы

Реализованы паттерны, которые CIRGen реально порождает для C:

1. `cir.get_global @f` — адрес функции;
2. `cir.load` из `cir.get_element` по `cir.global`, инициализированному
   `#cir.const_array<[#cir.global_view<@f>, ...]>` — типизированная таблица
   функций-указателей;
3. `cir.load` из локального `cir.alloca`, с проходом по `cir.store` в этот слот;
4. `cir.cast` — прозрачное приведение указателя на функцию.

Всё остальное честно остаётся `unresolved`, без угадывания.

### 3.5 Пилотные результаты

- `fnptr.c`: `call_it` → цели `[add, sub]`, `resolved_indirect_calls=1`,
  `unresolved=0`.
- PolyBench `atax`: 32/32 pointer-loads unknown, 15 внешних вызовов.
- PTABen `branch-call`: у `main` 4 конкретных points-to множества (совпадает с
  `MAYALIAS` ground truth), у `foo` — 6/6 unknown.
- MiBench `basicmath_large`: косвенный вызов через локальный слот разрешён в
  `puts` (CIRGen свернул `printf("...\n")` в `puts`).

### 3.6 Ограничения Phase 0

- Нет межмодульного анализа: цели видны только внутри одного CIR-модуля.
- Points-to по-прежнему только `cir.alloca`; глобалы/аргументы дают unknown.
- Нет анализа эффектов памяти (ModRef/escape) на уровне summary.
- Разрешение косвенных вызовов — эвристическое, только простые паттерны.
- `external_calls` шумят на заголовочных inline-функциях и libc-декларациях.
- JSON — не стабильный API; для интеграции нужен версионируемый schema.

## 4. Phase 1 (MVP реализован): summary на TU

**Статус:** пасс `cir-emit-summary` добавлен в `llvm-project`
(`clang/lib/CIR/Dialect/Analysis/CIREmitSummary.cpp`), схема —
[`cir-summary-schema.md`](cir-summary-schema.md). Проверено на 305 CIR-модулях
(PolyBench + PTABen + MiBench): 0 падений, JSON валиден. Type-ID схема сжала
summary jpeg с 7.5 МБ до 44 КБ.

```bash
C=/home/medicalwealth/llvm-project/build/bin/clang
OPT=/home/medicalwealth/llvm-project/build/bin/cir-opt

$C -fclangir -O0 -emit-cir -o - foo.c > foo.cir
$OPT foo.cir --cir-emit-summary -o /dev/null
$OPT foo.cir --cir-emit-summary='output=foo.summary.json' -o /dev/null
```

### 4.1 Точка pipeline

Summary надо снимать **до ABI-lowering** (`cir-cxxabi-lowering`,
`cir-call-conv-lowering`, `cir-target-lowering`), пока сохранены:

- полные типы указателей и структур;
- имена полей;
- структурированные циклы;
- function-pointer типы;
- source locations.

После ABI-lowering часть этой информации исчезает.

### 4.2 Содержимое summary

**Function summary:**

- символ, linkage/visibility, сигнатура в CIR-типах;
- атрибуты: `noalias`, `align`, `noundef`, `noreturn`, `pure/const` и т.п.;
- call graph: прямые вызовы, address-taken, косвенные вызовы с возможными целями;
- эффекты памяти: ModRef по аргументам, захват/escape аргументов, чтение/запись
  глобалов;
- alias/escape summary: возвращает ли алиас на аргумент, какие аргументы могут
  алиасировать;
- размер/число циклов/признак превышения лимитов анализа.

**Global summary:**

- тип, linkage, инициализатор (особенно `const_array` из `global_view` —
  таблицы функций, vtables, строки);
- address-taken и использования.

**Type/struct summary:**

- layout, имена полей, alignment (`cir.record_layout`, `!cir.struct`);
- сведения, полезные для field-sensitive alias analysis.

**Module summary:**

- triple/ABI, language/flags, версия CIR, список определений/деклараций.

### 4.3 Формат

Реализован **sidecar JSON** со схемой `cir-summary` v1:

- `schema`, `schema_version`, `producer`, `producer_version`;
- модульные метаданные (triple, ABI, language, ширины типов);
- `functions`, `globals`, `types`, `call_graph`;
- типы хранятся один раз в таблице и ссылаются локальными ID (`t0`, `t1`, ...);
  это делает размер линейным и убирает повторные полные type-spellings.

MLIR-атрибуты/bytecode как канонический формат — следующий шаг; JSON уже
достаточен для индекса и агента. Версионирование: `schema_version`
увеличивается только на breaking changes; подробности — в
[`cir-summary-schema.md`](cir-summary-schema.md).

### 4.4 Команды

```bash
C=/home/medicalwealth/llvm-project/build/bin/clang
OPT=/home/medicalwealth/llvm-project/build/bin/cir-opt

$C -fclangir -O0 -emit-cir -o - foo.c > foo.cir
$OPT foo.cir --cir-emit-summary -o /dev/null
$OPT foo.cir --cir-emit-summary='output=foo.summary.json' -o /dev/null
```

ModRef/escape-summary и points-to в MVP не входят — это расширения схемы
(Phase 2), а не текущий контракт.

## 5. Phase 2 (MVP реализован): link-time index (`cir-lto-index`)

**Статус:** standalone-инструмент `cir-lto-index` добавлен
(`clang/tools/cir-lto-index/cir-lto-index.cpp`), схема —
[`cir-lto-index-schema.md`](cir-lto-index-schema.md). Он читает N summary,
строит общий symbol table/call graph, разрешает межмодульные indirect targets
через `global_sources`/`function_sources` и выдаёт per-module план.

```bash
LTO=/home/medicalwealth/llvm-project/build/bin/cir-lto-index
$LTO a.summary.json b.summary.json -o index.json
```

Проверено на multi-TU примере: `b.c` вызывает `table[i](...)` через
`extern op_t table[2]`, определённую в `a.c`; индекс разрешает цели
`add`/`sub` с `resolution=cross_module_global`, а прямой вызов `foo` —
`cross_module_defined` с inline-кандидатом.

### 5.1 Схема

```
TU1.c --clang -fclangir--> CIR1 + summary1 --\
TU2.c --clang -fclangir--> CIR2 + summary2 ----> cir-lto-index --> plan1, plan2
TU3.c --clang -fclangir--> CIR3 + summary3 --/                      |
                                                                    v
                                     per-module CIR opt (import/inline/annotate)
                                                                    |
                                                                    v
                                                          LLVM IR -> object
```

### 5.2 Что делает индекс

1. Читает summary всех TU, строит symbol table (external by name, internal/private
   — module-local) и общий call graph.
2. Разрешает direct calls в определения, включая `cross_module_defined`.
3. Разрешает косвенные вызовы: сначала `targets` из summary, затем
   `global_sources` (таблицы функций-указателей из другой TU), затем
   `function_sources`. Оставшиеся помечаются `unresolved`.
4. Формирует план для каждой TU:
   - `cross_module_direct_calls` — вызовы, чьи определения в других TU;
   - `inline_candidates` — cross-module callee с `ops <= threshold` и
     clone-safety фактами (local state/TLS/guard/EH/varargs/no_inline
     исключены; address-taken pure разрешён);
   - `resolved_indirect_calls` / `unresolved_indirect_calls`;
   - `unresolved_external_calls`.
5. Отдаёт индекс и планы как JSON (`cir-lto-index` v1).

Межмодульные alias/escape факты, `noalias`-аннотации и удаление глобалов —
следующее расширение: для них в summary пока нет ModRef/escape данных.

### 5.3 Где брать «линкер»

- `cir-offload-merge` — только контейнер host/device; для общего линка нужен
  новый инструмент.
- Простой вариант: `mlir::SymbolTable` + `IRMapping` — клонировать функции в
  общий модуль, переименовывать internal-символы, разрешать конфликты.
- C++ сложнее: vague linkage, comdat, ODR, шаблоны, inline-функции. Начинать с C.

### 5.4 Два режима применения

**A. CIR-level LTO (амбициозный):**

- импорт тел функций в вызывающий модуль (как ThinLTO import);
- CIR-пассы инлайнинга/девиртуализации;
- затем обычный CIR → LLVM lowering и бэкенд.

**B. Hybrid (рекомендуется первым):**

- CIR используется для анализа и summary;
- решения передаются в LLVM в виде атрибутов/метаданных:
  `noalias`, `nonnull`, `align`, indirect-call targets, `!cir.summary`;
- дальше работает зрелый LLVM ThinLTO/бэкенд.

Режим B даёт большую часть выгоды при существенно меньшем риске: не нужно
поднимать стабильность CIR до уровня LTO-формата и переписывать линковку.

## 6. Phase 3: driver и артефакты

Реализовано в Stage 5: standalone `build/bin/cir-lto` принимает CIR-модули,
сам строит summaries/index, применяет devirt/import/inline/internalize,
lower'ит объекты и линкует. Per-module стадии параллельны (`--jobs`),
summary/object кеш content-addressed, есть JSON-отчёт.

Stage 5.4 добавил интеграцию в clang driver:

- `clang -O2 -fclangir-lto -c a.c -o a.o` печатает CIR bytecode object;
- `clang -O2 -fclangir-lto a.o b.o -o prog` выполняет pre-link шаг
  `cir-lto --emit-objects-only` (весь cross-module pipeline), подменяет
  CIR-входы оптимизированными объектами и запускает обычный linker job
  clang, сохраняя все compile/include/target/link флаги;
- управления pipeline: `-fclangir-lto-import`, `-fclangir-lto-profile=`,
  `-fclangir-lto-out-dir=`, `-fclangir-lto-report=`, `-fclangir-lto-jobs=`,
  `-fclangir-lto-cache-dir=`, `-fclangir-lto-no-cache`, `-Xclangir-lto <arg>`.

Осталось для полной интеграции:

- Артефакты:
  - CIR bitcode + summary в секции объектного файла (аналог `.llvm.lto`),
    сейчас intermediates — sidecar-файлы в out-dir;
  - поддержка linker-хука для не-GNU/ELF toolchain (Darwin/MSVC).
- Lazy per-function materialization из bitcode вместо чтения целого CIR.
- Совместимость: одинаковая версия CIR, triple/ABI, language options; иначе
  summary инвалидируется.
- C++/CUDA — после C: ABI, исключения, шаблоны; для CUDA — merged host/device CIR
  (`cir-offload-merge`) и cross-boundary alias analysis.

## 7. Дорожная карта и метрики

| Phase | Срок | Результат | Метрика |
|---|---|---|---|
| 0 | сделано | `cir-bottleneck-report` | отчёт по PTABen/PolyBench/MiBench |
| 1 | MVP готов | `cir-emit-summary` (JSON, type IDs) | 305 модулей, 0 падений; jpeg 44 КБ |
| 2 | MVP готов | `cir-lto-index`: cross-module indirect targets, direct edges, plans | multi-TU тест: `cross_module_global` add/sub, inline-кандидат foo |
| 3 | 1–2 месяца | импорт/инлайнинг или LLVM-аннотации | runtime/размер кода, compile-time overhead |
| 4 | позже | C++/CUDA | те же метрики + корректность ABI |

Критерии приёмки Phase 2:

- на multi-TU C-программе (например, MiBench jpeg) доля разрешённых косвенных
  вызовов заметно выше, чем при анализе одной TU;
- на PTABen precision/recall alias-анализа не хуже, чем у LLVM AA на тех же парах;
- агент/инструмент по summary находит ≥ N валидных оптимизационных
  возможностей, которые подтверждаются компиляцией и эталонными выходами.

## 8. Риски и открытые вопросы

1. **Стабильность CIR.** CIR активно развивается; summary должен быть
   версионирован, а LTO-формат — строго проверяться.
2. **ABI.** Межмодульный CIR должен быть на одном этапе lowering; иначе
   сигнатуры/типы несовместимы.
3. **C++.** ODR, weak/comdat, шаблоны, inline-функции — основной источник
   сложности; начинать с C.
4. **Анализы ранние.** Points-to только `alloca`; для summary нужны
   interprocedural/global расширения.
5. **Дублирование LLVM ThinLTO.** Полный CIR LTO может проиграть зрелому LLVM
   ThinLTO по стабильности; hybrid-режим снижает риск.
6. **Размер summary.** Типизированные сигнатуры и call graph могут быть
   большими; нужна компрессия/ленивая загрузка.
7. **Корректность.** Импорт/инлайнинг на CIR должен сохранять семантику
   (исключения, lifetime, ABI); нужен дифференциальный тест CIR vs LLVM.

## 9. Рекомендация

1. Оставить `cir-bottleneck-report` как рабочий инструмент «карты узких мест».
2. Следующий шаг — **summary + индекс без импорта тел** (Phase 1–2): это даёт
   измеримую пользу (разрешение косвенных вызовов, alias-факты) и проверяет
   гипотезу на реальных multi-TU программах.
3. Затем — hybrid: передавать summary в LLVM ThinLTO как атрибуты/метаданные.
4. Полный CIR-level LTO с импортом тел делать только если метрики Phase 2
   покажут, что высокоуровневая информация CIR даёт измеримый выигрыш.
