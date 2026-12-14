# CIR LTO index schema (`cir-lto-index`)

Версия схемы: **1**. Инструмент: `cir-lto-index`
(`clang/tools/cir-lto-index/cir-lto-index.cpp`).

## 1. Назначение

`cir-lto-index` — link-time половина ThinLTO-подобного pipeline. Он читает по
одному `cir-summary` v1 на TU, строит общий symbol table и call graph,
разрешает косвенные вызовы, цели которых лежат в другой TU, и выдаёт
per-module план оптимизаций.

Ключевой сценарий: TU A определяет таблицу функций-указателей, TU B вызывает
через неё. Summary B не видит инициализатор и оставляет вызов
`resolved=false`, но записывает `global_sources: ["table"]`. Индекс находит
определение `table` в summary A, берёт `function_targets` и разрешает вызов.

## 2. Использование

```bash
C=/home/medicalwealth/llvm-project/build/bin/clang
OPT=/home/medicalwealth/llvm-project/build/bin/cir-opt
LTO=/home/medicalwealth/llvm-project/build/bin/cir-lto-index

$C -fclangir -O0 -emit-cir -o - a.c > a.cir
$C -fclangir -O0 -emit-cir -o - b.c > b.cir
$OPT a.cir --cir-emit-summary='output=a.summary.json' -o /dev/null
$OPT b.cir --cir-emit-summary='output=b.summary.json' -o /dev/null
$LTO a.summary.json b.summary.json -o index.json
```

Опции:

| Опция | Описание |
|---|---|
| `-o <file>` | выходной JSON (по умолчанию stdout) |
| `-inline-threshold=<N>` | максимальное число операций для cross-module inline-кандидата (по умолчанию 500) |

Входные файлы обязаны иметь `schema == "cir-summary"` и
`schema_version == 1`; иначе инструмент завершается с ошибкой.

## 3. Разрешение символов

- Символы с linkage `internal`/`private`/`cir_private` считаются
  **module-local** и не смешиваются между TU.
- Остальные символы считаются **external** и мержатся по имени.
- Если у external-символа больше одного определения, он помечается
  `multiple_definitions: true` и не используется для разрешения (ambiguous).
- Для direct edge:
  - `intra_module` — callee определён в той же TU;
  - `cross_module_defined` — callee определён в другой TU;
  - `external_unresolved` — определения нет в линкуемом наборе.

## 4. Разрешение косвенных вызовов

Порядок:

1. Взять `targets` из summary и попытаться найти их определения
   (module-local, затем external).
2. Если целей нет — использовать `global_sources`: найти определение глобала в
   другой TU и взять его `function_targets`.
3. Если целей всё ещё нет — использовать `function_sources`: найти определения
   функций по имени.
4. Иначе вызов остаётся неразрешённым.

Поле `resolution`:

| Значение | Смысл |
|---|---|
| `within_module` | цели найдены и определены в той же TU |
| `cross_module_target` | summary уже дал цели, но их определения в других TU |
| `cross_module_global` | цели получены через глобал, определённый в другой TU |
| `cross_module_symbol` | цели получены через function source, определённый в другой TU |
| `unresolved` | определение не найдено |

`newly_resolved=true` означает, что summary оставил вызов неразрешённым, а
индекс его разрешил.

## 5. Верхний уровень выхода

| Поле | Описание |
|---|---|
| `schema` | `"cir-lto-index"` |
| `schema_version` | `1` |
| `producer` | `"cir-lto-index"` |
| `producer_version` | версия Clang |
| `inline_threshold` | использованный порог |
| `import_mode` | `all` или `profit` |
| `import_max_closure_ops`, `import_min_calls` | гейты profit-модели |
| `promote_virtual`, `max_promotion_targets` | closed-world virtual promotion |
| `modules` | список входных модулей |
| `symbols` | `external_functions`, `external_globals`, `local_functions`, `local_globals` |
| `comdat_groups` | ODR/COMDAT-группы, representative и fingerprint-консистентность |
| `call_graph` | `direct` и `indirect` |
| `plans` | per-module план |

### 5.1 `modules`

`path`, `module`, `triple`, `target_abi`, `functions`, `globals`,
`direct_calls`, `indirect_calls`.

### 5.2 `symbols`

External-функции/глобалы:

- `name`, `linkage`, `address_taken`, `ops`, `loops`;
- `uses_local_state`, `uses_tls`, `uses_guarded_static`, `uses_eh`,
  `uses_varargs`, `no_inline` — clone-safety факты;
- `definitions` и `declarations` — массивы путей модулей;
- `multiple_definitions` — bool;
- alias: `aliasee`, `is_alias`; available: `available_externally_definitions`,
  `optimization_definition`;
- у глобалов дополнительно `function_targets`, `function_target_order`,
  `vtable_slots`, `constant`, `written`, `escaped`.

Local-функции/глобалы дополнительно содержат `module` (путь).

### 5.3 `call_graph.direct`

```json
{
  "caller_module": "/tmp/b.cir",
  "caller": "call_foo",
  "callee": "foo",
  "callee_module": "/tmp/a.cir",
  "kind": "cross_module_defined"
}
```

### 5.4 `call_graph.indirect`

```json
{
  "caller_module": "/tmp/b.cir",
  "caller": "dispatch",
  "loc": "loc(...)",
  "resolved": true,
  "newly_resolved": true,
  "resolution": "cross_module_global",
  "targets": [
    {"module": "/tmp/a.cir", "name": "add"},
    {"module": "/tmp/a.cir", "name": "sub"}
  ],
  "global_sources": ["table"],
  "ordered_global": "table",
  "ordered_targets": ["sub", "add"],
  "function_sources": []
}
```

`ordered_global`/`ordered_targets` появляются, когда единственный global
source — exact array-of-function-pointers. `cir-apply-index` использует их для
`cir.switch` по индексу; порядок совпадает со слотами массива.

### 5.5 `plans[]`

Для каждой TU:

| Поле | Содержимое |
|---|---|
| `module` | путь модуля |
| `cross_module_direct_calls` | вызовы, чьи определения в других TU |
| `inline_candidates` | cross-module callee с `ops <= inline_threshold` и clone-safe фактами (address-taken pure разрешён) |
| `import_candidates` | выбранные roots: `callee`, опционально `import_name` для alias, `closure_ops`, safety facts |
| `import_rejections` | `callee`, `callee_module`, `reason`: `local_state`, `tls`, `guarded_static`, `eh`, `varargs`, `no_inline`, `closure_budget`, `hot_closure_budget`, `profit_cold`, `profit_closure` |
| `import_budget_used` | сумма closure ops, а не только ops root |
| `resolved_indirect_calls` | разрешённые косвенные вызовы (с целями и `resolution`) |
| `promotion_candidates` | опционально: virtual calls с closed-world guard-целями (`promotion`, `fallback`, `virtual_record`, `virtual_slot`) |
| `unresolved_indirect_calls` | оставшиеся неразрешёнными (с источниками) |
| `unresolved_external_calls` | direct-вызовы без определения в наборе |

План — это **рекомендация** для следующего этапа (CIR import/inline или
передача метаданных в LLVM), а не уже применённая трансформация.

## 5.6 Aliases, available_externally and COMDAT

- Function alias резолвится до aliasee для тела import, но call site
  перенаправляется с исходного alias spelling (`import_name`).
- Global alias таблицы резолвится до aliasee global при поиске
  `function_targets`; devirtualization сохраняет имя alias для direct call.
- `available_externally` даёт optimization definition; тело можно
  импортировать, хотя link definition должен прийти из другого объекта.
- `comdat_groups` содержит definitions по модулям, `representative_module`,
  `odr_consistent` и `body_fingerprint`. Пустое имя C++ comdat трактуется как
  per-symbol ODR unit. COMDAT-символы исключены из internalization.

## 6. Версионирование

- `schema_version` увеличивается только на breaking changes.
- Добавление необязательных полей версию не меняет.
- Потребитель обязан отвергать неизвестный `schema`/`schema_version`.
- Пути модулей в `definitions`/`declarations` — это пути summary-файлов,
  переданных в инструмент; они не обязаны совпадать с исходниками.

## 7. Ограничения текущей версии

- Alias-факты используются для direct/indirect targets, import и global
  таблиц; alias на произвольные выражения/секции не моделируются.
- `inline_candidates`/import — эвристика по `ops`, clone-safety фактам,
  профилю и closure budget; без точной cost model и branch hotness.
- Closure budget оценивается по direct/indirect графу и local-linkage
  функциям; он консервативен, но не учитывает все способы утечки указателей.
- Address-taken pure функции импортируются; функции с mutable local state
  блокируются.
- `available_externally` optimization representative используется, но
  link-time наличие сильного определения не проверяется.
- `comdat_groups` — диагностика ODR; representative выбирается
  детерминированно, но полный ODR type graph не строится.
- Один summary = одна TU; глобальная нумерация типов между TU не выполняется.

## 8. Следующий шаг

- Добавить в summary ModRef/escape факты и использовать их в индексе.
- Передавать план в per-module CIR-пасс (devirtualization/promotion) или в
  LLVM как атрибуты/метаданные.
- Добавить cost model для inline-кандидатов и учёт циклов.
