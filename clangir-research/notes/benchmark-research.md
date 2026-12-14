# Бенчмарки для исследования: ClangIR как источник оптимизационных возможностей для агента

Дата: 2026-12-12. Локальная сборка: `clang version 24.0.0git` (`build/bin/clang -fclangir`), ClangIR уже в основной ветке.
Рабочее пространство: `/home/medicalwealth/clangir-research/`.

## TL;DR

1. Собран и проверен стартовый корпус из трёх наборов:
   - **PTABen** — микро-тесты на alias/points-to/function pointers, с ground truth в виде макросов `MAYALIAS`/`NOALIAS`/`MUSTALIAS`;
   - **TSVC_2** — 138 ядер-циклов для векторизации/анализа зависимостей;
   - **PolyBench/C 4.2.1** — 30 кернелов с регулярными доступами к памяти и статическим управлением.
2. Все три компилируются локальным `clang -fclangir`:
   - TSVC — 1/1 файл;
   - PolyBench — 30/30 кернелов (31-й файл `Nussinov.orig.c` — альтернативная версия, падает);
   - PTABen — 813/849 C-тестов (95.8%) с флагами, приближенными к самому SVF.
3. Ключевое ограничение: **текущий CIR points-to отслеживает только `cir.alloca`** (flow-insensitive, лимит 5000 операций на функцию). Поэтому:
   - на PolyBench все 1110 замечаний — `points to [unknown]` (массивы приходят аргументами);
   - на PTABen 321 из 1616 замечаний (19.9%) дают конкретные множества объектов.
   Вывод: **PTABen — основной бенчмарк для alias/points-to**, TSVC и PolyBench — для структурированных циклов, memory-паттернов и alignment.
4. LLVM IR после оптимизации теряет высокоуровневую информацию, CIR её сохраняет:
   - TSVC при `-O2`: CIR — 330 `cir.for`, 793 именованных `alloca`, 36 585 `loc(...)`; LLVM IR без `-g` — 0 отладочных локаций, 7191 бестиповый `ptr`.
   - PolyBench: 116 различных типов указателя в CIR против 1 (`ptr`) в LLVM IR.
   - `sum_pair`: CIR — `cir.get_member %p[0] {name = "x"}`; LLVM — `getelementptr i8, ptr %p, i64 4` (структура и имя поля потеряны).
5. MiBench скачан с зеркала `embecosm/mibench`: 115/122 файлов (94.3%) компилируются в CIR, 622 функции, **735 косвенных вызовов**, все функции ≤5000 операций. Points-to на нём даёт 0 конкретных множеств из 15 428 — реальные указатели приходят из аргументов/malloc/глобалов. Это и есть основной исследовательский gap.

---

## 1. Критерии отбора

| Критерий | Зачем |
|---|---|
| Компилируется через `-fclangir` | CIR должен быть получен без ручной правки источника |
| Функции умеренного размера (≤ ~5000 операций) | Ограничение `cir::PointsToLimits::maxOperations`; иначе анализ сдаётся и выдаёт `unknown` |
| Есть ground truth | PTABen-макросы, классификация циклов TSVC, известные преобразования PolyBench |
| Покрытие аспектов | aliasing, memory accesses, alignment, indirect calls + struct/SROA, signedness, lifetime |
| Лицензия | возможность использовать в исследовании и не нарушить распространение |
| Автоматизация | сборка/эмиссия IR/анализ без интерактивных шагов |
| Масштабируемость | от микро-функций до whole-program и до сотен тысяч функций |

## 2. Каталог бенчмарков

### 2.1 PTABen (SVF Test-Suite) — Tier 1: aliasing / points-to / indirect calls

- Источник: <https://github.com/SVF-tools/Test-Suite>
- Состав: 918 C-файлов и 61 C++-файл; ~400 рукописных программ/сниппетов. Категории: `basic_c_tests`, `complex_tests`, `fs_tests` (flow-sensitive), `cs_tests` (context-sensitive), `path_tests`, `mta`, `mem_leak`, `double_free`, `ae_*_tests`, `non_annotated_tests` и др.
- Ground truth: макросы в каждом тесте — `MUSTALIAS`, `PARTIALALIAS`, `MAYALIAS`, `NOALIAS`, `EXPECTEDFAIL_*`; для concurrency — `RC_ACCESS`. Это позволяет автоматически проверять precision/recall alias-анализа.
- Проверка компиляции: 849 C-тестов (исключены каталоги `*fail*`), из них 813 компилируются (95.8%) с флагами:
  `-fclangir -emit-cir -O0 -I. -include stdlib.h -include string.h -Wno-implicit-function-declaration -Wno-everything`.
- Остаточные отказы (36): 16 `complex_tests`, 12 `basic_c_tests`, 7 `ae_assert_tests`, 1 `mem_leak`. Причины:
  - `aggregate-local-branch.c`: `ClangIR code gen Not Yet Implemented: calling convention: swiftcall`;
  - `global-array.c`: конфликт объявления `memcpy` в самом тесте;
  - `complex_tests/swap-heap*.c`: тест сам объявляет `malloc` с конфликтующим типом.
  То есть часть отказов — дефекты тестов, а не CIR.
- Alias-релевантный срез (basic + complex + fs + cs): 160 тестов, все 160 сгенерированы в текстовый CIR.
- Points-to на этом срезе: **1616** замечаний `[Analysis]`, из них **321 конкретное** множество (19.9%), 1295 `[unknown]`, 373 `[Missed] Escaped`.
  Пример (`branch-call.c`, context-insensitivity): для `main` анализ даёт `points to [a, b]` и `points to [b, c]`, что соответствует `MAYALIAS(m,n)` в ground truth.
- Лицензия: у репозитория Test-Suite нет отдельного LICENSE; SVF распространяется под **AGPL-3.0**. Для внутреннего исследования — ок; для перераспространения/коммерческого использования нужно юридически проверить.
- Роль: основной источник ground truth по алиасам и указателям; микро-функции идеально ложатся в лимиты CIR points-to.

### 2.2 TSVC_2 — Tier 1: циклы, зависимости, restrict/векторизация

- Источник: <https://github.com/UoB-HPC/TSVC_2> (обновлённая C-версия TSVC; исправлены баги исходной версии UIUC).
- Состав: 158 функций, из них **138 ядер** (`s000`…`s4121`) + инициализация/checksum/main; 636 КБ.
- Ground truth: классификация циклов и результаты векторизации из работ Callahan–Dongarra–Levine и последующих исследований; TSVC_2 даёт воспроизводимую структуру и фиксирует проблемы исходной версии.
- CIR-метрики (O0): 330 `cir.for`, 703 `cir.scope`, 361 `cir.get_member`, 33 `cir.ptr_stride`, 793 `alloca` (638 именованных). LLVM IR (O0): 1436 `br`, 8630 бестиповых `ptr`.
- При `-O2` CIR сохраняет 330 `cir.for`, 793 именованных `alloca`, 36 585 `loc(...)`.
- Ограничение: массивы в TSVC — глобальные или приходят через `struct args_t *`; текущий points-to видит только аргумент/глобал → `unknown`. TSVC полезен для структурного анализа циклов, restrict/noalias и зависимостей, но не для демонстрации CIR points-to.
- Лицензия: UIUC, MIT-подобная (`license.txt`).
- Роль: цикловые преобразования (fusion/interchange/tiling/unrolling), анализ зависимостей, векторизация, проверка того, что CIR не «схлопывает» исходную структуру.

### 2.3 PolyBench/C 4.2.1 — Tier 1: memory accesses, alignment, регулярные циклы

- Источник: официальная страница OSU / SourceForge; используемое зеркало — <https://github.com/jonathanvdc/PolyBenchC-4.2.1>.
- Состав: **30 кернелов** (linear algebra, stencils, medley, datamining), 120 функций, 1.3 МБ; статическое управление, регулярные многомерные массивы.
- CIR-метрики: 333 `cir.for`, 548 `cir.scope`, 540 `cir.ptr_stride`, 4060 `load`, 1661 `store`, 892 именованных `alloca` из 922; **116 различных типов указателя** (для сравнения: в LLVM IR — 1, `ptr`).
- Points-to: 1110 замечаний, **все** `[unknown]` (19 `[Missed]`) — массивы передаются аргументами. Это не дефект бенчмарка, а свойство текущего анализа; для PolyBench нужны alias-анализы, учитывающие аргументы/глобалы, либо `restrict`-разметка.
- Ground truth: известные полиэдральные преобразования (tiling, interchange, fusion) и эталонные выходы; удобно проверять, находит ли агент легальные и полезные трансформации.
- Лицензия: Ohio State University Software Distribution License (research; для коммерческого использования — контакт с OSU).
- Роль: memory access patterns, alignment, loop structure, оценка loop-трансформаций; не points-to.

### 2.4 MiBench / llvm-test-suite — Tier 2: whole-program реализм

- Источник: <https://github.com/embecosm/mibench> (оригинальный код MiBench с сайта University of Michigan; 256 МБ, 1087 C-файлов). Альтернатива — <https://github.com/llvm/llvm-test-suite>, подкаталог `MultiSource/Benchmarks/MiBench` (клон оборвался по таймауту сети, при необходимости повторить).
- Что даёт: реальные программы (jpeg, lame, typeset, ghostscript, qsort, susan, blowfish, rijndael, sha, adpcm, crc32, fft, gsm, basicmath, bitcount, patricia, dijkstra), indirect calls через function pointers/callbacks, реальные memory-паттерны, большие функции.
- Проверка: выбранный срез из 14 бенчмарков — 122 C-файла, **115 компилируются (94.3%)**; отказы — платформенно-специфичные файлы (`jmemmac.c`, `jmemdos.c`, `sgicaudio.c`, `suncaudio.c`, `ansi2knr.c`, `aesxam.c`).
- CIR-метрики среза: 622 функции, все ≤5000 операций (максимум — `encrypt`/`decrypt` по 4064), 3781 именованных `alloca` из 4042, **735 косвенных вызовов** (jpeg `jpeg_compress_struct`-callbacks, susan и др.).
- Points-to: 15 428 замечаний `[Analysis]`, **0 конкретных** (все `unknown`), 168 `[Missed]` — указатели приходят из аргументов, `malloc` и глобалов, а анализ отслеживает только `cir.alloca`.
- Лицензии: у зеркала нет отдельного общего LICENSE; MiBench распространяется для research-использования, у части программ свои лицензии (проверять каталоги; часть — GPL).
- Роль: whole-program реализм, косвенные вызовы, межпроцедурные эффекты; после доработки points-to (глобалы/аргументы) — основной набор для проверки переносимости методики.

### 2.5 AnghaBench — Tier 3: масштаб и mining паттернов

- Источник: <https://github.com/brenocfg/AnghaBench>, статья CGO 2021.
- Состав: ~1 млн компилируемых C-функций, извлечённых из GitHub (Linux, Redis, Git, PHP и др.); функции компилируются, но не обязаны исполняться; есть single-function и multi-function варианты, признаки LLVM IR.
- Плюс: огромный корпус для автоматического поиска паттернов и для обучения/оценки агента; функции малы и хорошо ложатся в лимиты points-to.
- Минус: лицензии наследуются от исходных проектов (per-function); это не «бенчмарк с эталонным ответом», а датасет.
- Роль: масштабирование после валидации методики на PTABen/TSVC/PolyBench; особенно полезен для агентного поиска однотипных оптимизаций.

### 2.6 SPEC CPU 2017/2026 — Tier 3: индустриальный реализм

- Лицензия: приобретается; в открытом доступе нет.
- Плюс: ClangIR-команда уже отчитывается о паритете на SPEC CPU 2017/2026, LAMMPS, OpenFOAM, Eigen, libc++ — то есть инфраструктура компиляции проверена.
- Роль: финальная проверка на «настоящем» коде, если позволяют лицензия и бюджет времени.

### 2.7 Что добавить позже

- **cBench** — набор для code-size/embedded (доступны зеркала, лицензии смешанные).
- **Rodinia / HeCBench / PolyBench-GPU** — GPU-паттерны; особенно интересны для merged host/device CIR (GSoC 2026: cross-boundary alias analysis, до 1.67× geomean на отдельных кейсах).
- **Eigen / CUTLASS** — C++ с интенсивным aliasing и шаблонами; проверка зрелости C++ CIR.
- **LAMMPS / OpenFOAM** — большие научные приложения (используются в отчётах ClangIR).

## 3. Матрица покрытия аспектов

| Аспект | PTABen | TSVC | PolyBench | MiBench | Что даёт CIR |
|---|---|---|---|---|---|
| Aliasing / points-to | **основной**: 160 alias-тестов, макросы-ground truth | restrict/noalias, зависимости | косвенно (массивы-аргументы) | реальные указатели | `cir.alloca` как объект, `cir.get_member`, типизированные `!cir.ptr`, points-to через память |
| Memory accesses | микро | циклы | **основной**: 4060 load / 1661 store | jpeg/bzip2/gzip | `cir.ptr_stride` с типом элемента, `cir.get_element`, array-типы |
| Alignment | — | глобальные массивы | массивы, `_Alignas`-примеры | malloc/буферы | `align(N)` на `alloca`/`global`, array-типы, `alignof` |
| Indirect calls | **CI-funptr**, funptr-тесты | 1 косвенный вызов | 0 | qsort/callbacks | полный тип `!cir.ptr<!cir.func<...>>`, `cir.call %f` с сигнатурой, типизированные глобальные инициализаторы |
| Struct / SROA | aggregate-тесты (часть не компилируется) | `args_t` | — | C++ | `cir.get_member {name = "x"}`, `!cir.struct` с layout |
| Signedness / overflow | — | индексы | индексы | — | `!s32i` vs `!u32i`, `cir.cmp`; LLVM сохраняет только `nsw/nuw` |
| Lifetime / escape | escape-тесты | scopes | scopes | — | `cir.scope`, `cir.lifetime.start/end`, именованные `alloca` |
| Loop transforms | — | **основной**: 330 циклов | **основной**: 333 цикла | реальные циклы | `cir.for/while/do` + `loc(...)` вместо CFG |

## 4. Что именно даёт CIR по сравнению с LLVM IR

### 4.1 Типизированные указатели

LLVM перешёл на opaque pointers: в TSVC IR 8630 указателей, и все они — `ptr`; в PolyBench — 1 уникальный тип. CIR сохраняет pointee-тип везде:

```mlir
// CIR, saxpy
%arg1: !cir.ptr<!cir.float>
%4 = cir.get_global @ops : !cir.ptr<!cir.array<!cir.ptr<!cir.func<(!s32i, !s32i) -> !s32i>> x 2>>
```

```
; LLVM IR, saxpy
define void @saxpy(i32 %n, ptr noalias %a, ptr noalias %b, float %k)
```

Практическая ценность: type-based alias analysis, вывод alignment из типа, восстановление сигнатур косвенных вызовов, поиск ошибок приведения типов.

### 4.2 Поля структур и имена

```mlir
// CIR
%3 = cir.get_member %2[0] {name = "x"} : !cir.ptr<!rec_Pair> -> !cir.ptr<!s32i>
%6 = cir.get_member %5[1] {name = "y"} : !cir.ptr<!rec_Pair> -> !cir.ptr<!s32i>
```

```
; LLVM IR (O0 и O2), sum_pair
%0 = load ptr, ptr %p.addr, align 8
%x = getelementptr inbounds nuw i8, ptr %0, i64 0
%y = getelementptr inbounds nuw i8, ptr %2, i64 4
```

Практическая ценность: field-sensitive alias analysis и SROA без TBAA; агент видит `x`/`y`, а не байтовые смещения.

### 4.3 Структурированное управление и source locations

CIR сохраняет `cir.for`, `cir.while`, `cir.do`, `cir.if`, `cir.scope` и `loc(...)` даже при `-O2`. LLVM IR — это CFG из `br`; при `-O2` LLVM уже выполнил часть преобразований, а без `-g` локаций нет вовсе.

Цифры для TSVC:
- CIR O2: 330 циклов, 793 именованных `alloca`, 36 585 `loc(...)`;
- LLVM O2: 163 `alloca`, 0 `llvm.dbg`, 7191 `ptr`.

Практическая ценность: агент может рассуждать о циклах и исходных строках напрямую, а не восстанавливать LoopInfo/доминирование; проще формулировать и проверять loop-трансформации и возвращать патч в исходник.

### 4.4 Косвенные вызовы

```mlir
// CIR
%4 = cir.get_global @ops : !cir.ptr<!cir.array<!cir.ptr<!cir.func<(!s32i, !s32i) -> !s32i>> x 2>>
%7 = cir.get_element inbounds %4[%6 : !s64i] : ... -> !cir.ptr<!cir.ptr<!cir.func<(!s32i, !s32i) -> !s32i>>>
%8 = cir.load align(8) %7 : ..., !cir.ptr<!cir.func<(!s32i, !s32i) -> !s32i>>
%11 = cir.call %8(%9, %10) : (!cir.ptr<!cir.func<...>>, ...) -> !s32i
```

```
; LLVM IR
%arrayidx = getelementptr inbounds [8 x i8], ptr @ops, i64 %idxprom
%1 = load ptr, ptr %arrayidx, align 8
%call = call i32 %1(i32 %2, i32 %3)
```

Практическая ценность: indirect-call promotion/devirtualization, анализ достижимости целей, проверка сигнатур; типы целей видны через загрузку из памяти.

### 4.5 Знаковость и семантика операций

```mlir
cir.func @wrap(%arg0: !u32i) -> !u32i {
  %4 = cir.add %2, %3 : !u32i
  %6 = cir.cmp lt %4, %5 : !u32i
}
```

LLVM: `i32` без знака (сохраняются только `nsw/nuw` и диапазоны). CIR различает `!s32i`/`!u32i`, `cir.cast integral/ptr_to_bool/array_to_ptrdecay/bitcast`, `cir.ternary` и т.п.

### 4.6 Что CIR *не* даёт (важно для честного сравнения)

- `restrict` на аргументах уже есть в LLVM как `noalias`; в примере `saxpy` CIR и LLVM совпадают.
- `align(64)` на глобалах/`alloca` есть и в LLVM (`align 64`).
- `cir.ptr_stride inbounds` соответствует `getelementptr inbounds`; LLVM GEP тоже содержит тип элемента в самой инструкции (но не в типе указателя).
- Текущий CIR points-to — ранний: только `alloca`, flow-insensitive, лимиты 5000 операций / 100 объектов / 32 визита; при превышении отдаёт `unknown`. На больших функциях и на указателях из аргументов/глобалов он пока слабее зрелых LLVM AA.
- CIR многословнее: 17 579 операций против 8 748 в LLVM на TSVC O0 (allocas/loads/stores/casts), что увеличивает контекст для агента.

## 5. Методика сравнения трёх представлений

### 5.1 Фиксированный pipeline

```bash
C=/home/medicalwealth/llvm-project/build/bin/clang
$C -fclangir -O0 -emit-cir -o - bench.c > bench.O0.cir      # текст, не bytecode!
$C -fclangir -O2 -emit-cir -o - bench.c > bench.O2.cir
$C -O0 -emit-llvm -S bench.c -o bench.O0.ll
$C -O2 -emit-llvm -S bench.c -o bench.O2.ll
```

Важно: `-emit-cir -o file.cir` пишет **MLIR bytecode**. Для текста используйте `-o -` (или `cir-opt file.cir -o text.mlir`).

### 5.2 Анализы CIR

```bash
cir-opt bench.O0.cir \
  --remarks-filter=points-to -o /dev/null \
  -pass-pipeline='builtin.module(cir.func(test-cir-points-to))' 2> points-to.txt
```

Замечания имеют вид:

```
remark: [Analysis] PointsTo | Function=main | Remark="points to [a, b]"
remark: [Missed] Escaped  | Function=main | Remark="the address of a escapes"
```

Тестовый alias-пасс (`test-cir-alias-analysis`) требует ручных `test.ptr`-аннотаций на операциях, поэтому для реальных бенчмарков он не подходит «из коробки». Варианты:
1. использовать points-to remarks (работает на любом CIR);
2. написать небольшой pass-драйвер, который обходит memory-операции и печатает `AliasAnalysis::alias(a,b)`;
3. для эталонных CIR-тестов использовать `clang/test/CIR/Analysis/*.cir`.

### 5.3 LLVM baseline

- `opt -passes='print<alias-sets>'` — alias sets по memory-операциям;
- `opt -passes=aa-eval` (в новом PM печатает только при включённых опциях `print-*`; проще использовать legacy-режим или собственный драйвер);
- `opt -passes='print<loops>'`, `print<scalar-evolution>` — циклы/индукционные переменные;
- `llc -O2` + запуск — проверка легальности и эффекта трансформаций.

### 5.4 Протокол «три представления + LLM»

Для каждого бенчмарка/функции готовим три входа:
1. исходник C;
2. LLVM IR (O0 и O2);
3. CIR (O0 и O2).

Одинаковый промпт (на русском или английском):

> Ты — компиляторный эксперт. Дан фрагмент на {C | LLVM IR | CIR}. Найди оптимизационные возможности, укажи: (а) место (строка/операция), (б) какое преобразование, (в) почему оно легально именно здесь (алиасы, границы, alignment, зависимости), (г) ожидаемый эффект, (д) риск/необходимые проверки. Не предлагай преобразования, которые уже сделаны в данном представлении.

Прогоняем через несколько моделей (Claude, GPT, Perplexity/др.) и сравниваем:
- **precision/recall по ground truth** (PTABen: alias-пары; TSVC: класс цикла/векторизуемость; PolyBench: известные трансформации);
- **валидность** (патч компилируется, программа проходит эталонные выходы);
- **эффект** (время/размер кода после применения);
- **стоимость** (токены/время агента);
- **уникальность**: какие возможности найдены только по CIR, только по LLVM IR, по исходнику.

Абляции, которые показывают вклад именно CIR:
- CIR с именами/loc vs CIR без них;
- CIR с типами vs «обезличенный» CIR (ptr → generic);
- CIR O0 vs O2 (сколько высокоуровневой информации переживает оптимизацию);
- LLVM O0 vs O2 (что агент может восстановить из CFG).

### 5.5 Автоматизация

- `scripts/ir_stats.py` — статистика функций/операций/указателей для CIR и LLVM IR (уже в workspace).
- `scripts/emit_ir.py` (следующий шаг) — пакетная эмиссия CIR/LLVM для манифеста бенчмарков.
- `scripts/run_points_to.sh` — пакетный запуск points-to remarks.
- `scripts/ground_truth_ptaben.py` — парсер `MAYALIAS`/`NOALIAS` и сопоставление с результатами анализа.
- `scripts/agent_compare.py` — вызовы моделей, сбор ответов, LLM-judge по рубрике.

## 6. Пилотные результаты (что уже проверено)

### 6.1 Компиляция

| Набор | Файлов/тестов | Успешно | Комментарий |
|---|---:|---:|---|
| TSVC_2 | 1 файл (158 функций) | 1/1 | 138 ядер, 330 циклов |
| PolyBench 4.2.1 | 30 кернелов (+1 alt) | 30/30 | `Nussinov.orig.c` — альтернативная версия, не входит в 30 |
| PTABen (C) | 849 | 813 (95.8%) | флаги SVF-подобные; 36 отказов, часть — дефекты тестов |
| PTABen (alias-срез) | 160 | 160 | basic + complex + fs + cs |
| MiBench (embecosm mirror) | 122 | 115 (94.3%) | срез из 14 бенчмарков; отказы — платформенные файлы |

### 6.2 CIR vs LLVM IR (структурная информация)

| Метрика | TSVC CIR | TSVC LLVM | PolyBench CIR | PolyBench LLVM |
|---|---:|---:|---:|---:|
| Функции | 158 | 158 | 120 | 120 |
| Структурированные циклы | 330 | — | 333 | — |
| `br` | — | 1436 | — | — |
| `cir.scope` | 703 | — | 548 | — |
| `get_member` | 361 | — | 0 | — |
| `ptr_stride` | 33 | — | 540 | — |
| Уникальные типы указателя | 49 (float, array, struct, func) | 1 (`ptr`) | 116 | 1 (`ptr`) |
| Именованные `alloca` | 638/793 | 639/639 | 892/922 | — |
| `loc(...)` при O2 | 36 585 | 0 (без `-g`) | — | — |

### 6.3 Points-to применимость

| Набор | Analysis | Конкретные | `unknown` | Missed |
|---|---:|---:|---:|---:|
| PolyBench (30 кернелов) | 1110 | 0 | 1110 | 19 |
| PTABen (160 alias-тестов) | 1616 | 321 (19.9%) | 1295 | 373 |
| MiBench (115 файлов) | 15 428 | 0 | 15 428 | 168 |
| TSVC | в основном unknown | — | — | — |

Интерпретация:
- PolyBench/TSVC/MiBench — «плохие» бенчмарки для текущего points-to: данные приходят из аргументов/глобалов/malloc, анализ их не отслеживает.
- PTABen — «хороший»: локальные объекты, много указателей, есть эталонные alias-пары.
- Это одновременно и исследовательская возможность: расширить points-to на глобалы/аргументы (interprocedural, field-sensitive) — тогда PolyBench/TSVC/MiBench станут пригодны для alias-оценки.

## 7. Рекомендуемый стартовый корпус

**Волна 1 (сейчас):**
- PTABen: 160 alias-тестов (basic/complex/fs/cs) + CI-funptr для indirect calls.
- TSVC: 138 ядер, приоритет — циклы с restrict/зависимостями и косвенными обращениями.
- PolyBench: 30 кернелов, приоритет — stencils (heat-3d, fdtd-2d, jacobi, seidel) и linear algebra (gemm, 2mm, 3mm, atax, bicg).
- MiBench: 115 файлов, приоритет — jpeg (735 indirect calls по срезу), susan (pointers), qsort (callback), dijkstra/patricia (memory).

**Волна 2:**
- C++: Bullet/7zip/Eigen — виртуальные вызовы, шаблоны, aliasing (C++ CIR уже self-hosting, но нужен отдельный compile-check).

**Волна 3:**
- AnghaBench — масштаб и mining паттернов.
- SPEC CPU — если появится лицензия.

## 8. Следующие шаги

1. При необходимости добрать `llvm-test-suite` (MultiSource/Shootout/Bullet) — MiBench уже скачан и проверен.
2. Написать парсер ground truth PTABen (`MAYALIAS`/`NOALIAS` → ожидаемые пары) и оценить precision/recall CIR points-to на 160 тестах.
3. Расширить CIR points-to на глобалы/аргументы (или добавить interprocedural/field-sensitive режим) — это откроет PolyBench/TSVC для alias-экспериментов.
4. Сделать pass-драйвер alias-анализа для реального CIR (без `test.ptr`), чтобы сравнивать CIR AA с LLVM AA на одних и тех же парах.
5. Собрать агентный harness: 20–30 функций из PTABen/TSVC/PolyBench × 3 представления × 2–3 модели; рубрика + ground truth + проверка патчей.
6. Отдельно исследовать C++/CUDA (merged host/device CIR) — там ожидаются самые интересные межпроцедурные эффекты.

## 9. Источники

- ClangIR docs: <https://clang.llvm.org/docs/CIR/index.html>
- ClangIR points-to analysis: `clang/docs/CIR/PointsToAnalysis.md` (локально) и <https://clang.llvm.org/docs/CIR/PointsToAnalysis.html>
- TSVC_2: <https://github.com/UoB-HPC/TSVC_2>
- PolyBench/C 4.2.1: <https://github.com/jonathanvdc/PolyBenchC-4.2.1>, <https://sourceforge.net/projects/polybench/>
- PTABen / SVF Test-Suite: <https://github.com/SVF-tools/Test-Suite>, <https://github.com/SVF-tools/SVF>
- AnghaBench: <https://github.com/brenocfg/AnghaBench>, paper: <https://homepages.dcc.ufmg.br/~fernando/publications/papers/FaustinoCGO21.pdf>
- MiBench (оригинальный код): <https://github.com/embecosm/mibench>
- llvm-test-suite: <https://github.com/llvm/llvm-test-suite>
- ClangIR 2026 talks (benchmarks, high-level optimization opportunities): <https://clang.llvm.org/docs/CIR/index.html#talks-and-posts>
- ClangIR progress reports: <https://discourse.llvm.org/t/clangir-progress-report-oct-nov-2026/93084>

## 10. Production-набор Stage 4.2

Для проверки CIR cross-module pipeline на коде, близком к продукционному,
добавлены четыре open-source C-проекта (manifest:
`benchmarks/manifest.tsv`, harness: `llvm-project/experiments/cir-lto/scale`):

| Проект | Версия | TU | Лицензия | Роль |
|---|---:|---:|---|---|
| bzip2 CLI + libbzip2 | 1.0.8 | 8 | bzip2 BSD-like | compression, stdin/stdout, `goto` |
| zlib + minigzip | 1.3.1 | 16 | zlib | production library, file/stdin I/O |
| lz4 CLI + liblz4 | 1.9.4 | 9 | BSD-2-Clause lib; GPL-2.0 CLI | compression, benchmark mode |
| Lua | 5.4.7 | 33 | MIT | interpreter/VM, recursive state, varargs, heavy stress |

Почему именно они:

- это **реальные multi-TU приложения/библиотеки**, а не microbench';
- детерминированный вывод: сжатые потоки сравниваются byte-for-byte;
- покрывают `goto`/labels, большие функции, function pointers, COMDAT-less C,
  varargs, TLS/static state и рекурсивные структуры;
- сборка не требует autotools/CMake: harness компилирует явные списки TU и
  подаёт одинаковые флаги native/CIR;
- лицензии разрешают локальные исследования.

Текущий production gate — bzip2 + zlib + lz4 (33 TU): 3/3 pass, сжатые
потоки идентичны native, CIR object `.text` 1.02x/1.22x/0.60x, runtime
≈1.00x, build 9.0 → 33.5 с. Lua остаётся отдельным heavy stress case:
33 TU, 83 MiB summary на initial фазе; используется для поиска ограничений
inliner/varargs/ABI, а не как pass/fail benchmark.

SPEC CPU не используется (проприетарная лицензия), llvm-test-suite clone
слишком тяжёл для текущей среды, PARSEC/DaCapo ориентированы на другие
языки/модели.
