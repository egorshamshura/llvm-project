# CIR summary schema (`cir-summary`)

Версия схемы: **1**. Пасс: `cir-emit-summary` (implementation:
`clang/lib/CIR/Dialect/Analysis/CIREmitSummary.cpp`).

## 1. Назначение

Summary — это per-TU снимок высокоуровневой информации CIR, который позже
читает межмодульный `cir-lto-index` (ThinLTO-подобный pipeline). Он отвечает на
вопросы:

- какие функции определены/объявлены, с какими CIR-сигнатурами и linkage;
- какие глобалы есть, какого они типа и на какие функции/глобалы ссылаются
  их инициализаторы (таблицы функций-указателей, vtables, строки);
- какие record-типы и layout'ы есть в модуле;
- кто кого вызывает (direct call graph);
- какие цели у косвенных вызовов (`indirect targets`).

Summary намеренно **не** содержит полные type-spellings в каждом поле: типы
хранятся один раз в таблице и ссылаются по локальным ID (`t0`, `t1`, ...).
Это сохраняет размер линейным даже для рекурсивных C-структур.

## 2. Использование

```bash
C=/home/medicalwealth/llvm-project/build/bin/clang
OPT=/home/medicalwealth/llvm-project/build/bin/cir-opt

$C -fclangir -O0 -emit-cir -o - foo.c > foo.cir
$OPT foo.cir --cir-emit-summary -o /dev/null
$OPT foo.cir --cir-emit-summary='output=foo.summary.json' -o /dev/null
```

Summary снимается с CIR **до ABI-lowering**, пока сохранены полные типы,
структуры, function-pointer типы и source locations.

## 3. Верхний уровень

| Поле | Тип | Описание |
|---|---|---|
| `schema` | string | всегда `"cir-summary"` |
| `schema_version` | integer | версия схемы; сейчас `1` |
| `producer` | string | `"cir-emit-summary"` |
| `producer_version` | string | полная версия Clang |
| `module` | string | имя CIR-модуля (обычно путь к исходнику) |
| `triple` | string | target triple |
| `target_abi` | string | `cir.target_abi` |
| `language` | string | `cir.lang` (например, `#cir.lang<c>`) |
| `size_type_width` | integer | ширина `size_t` в битах |
| `int_type_width` | integer | ширина `int` в битах |
| `functions` | array | function summaries, отсортированы по имени |
| `globals` | array | global summaries, отсортированы по имени |
| `types` | array | table of types, в порядке присвоения ID |
| `call_graph` | object | `direct` и `indirect` edges |

## 4. Function summary

| Поле | Описание |
|---|---|
| `name` | symbol name |
| `is_declaration` | true для `cir.func` без тела |
| `linkage` | `stringifyGlobalLinkageKind` (`external`, `internal`, ...) |
| `visibility` | default/hidden/protected |
| `sym_visibility` | MLIR visibility, если задана |
| `calling_conv` | `stringifyCallingConv` (`c`, `spir_function`, ...) |
| `loc` | source location |
| `address_taken` | адрес функции используется в CIR (`cir.get_global`, initializer) |
| `signature.inputs` | массив type ID |
| `signature.returns` | массив type ID |
| `signature.vararg` | bool |
| `arg_attrs` | массив объектов: атрибуты каждого аргумента (например, `llvm.noalias`, `llvm.noundef`) |
| `res_attrs` | массив объектов: атрибуты результата |
| `ops` | число операций в теле (приблизительно, рекурсивно) |
| `loops` | число `cir.for`/`while`/`do` |
| `ifs` | число `cir.if` |
| `allocas` | число `cir.alloca` |
| `loads`/`stores` | число `cir.load`/`cir.store` |
| `direct_calls` | число прямых вызовов |
| `indirect_calls` | число косвенных вызовов |
| `unresolved_indirect_calls` | сколько косвенных вызовов не разрешено |
| `external_calls` | вызовы объявлений/неизвестных символов |
| `inline_kind` | `inline_hint`/`no_inline`, если задан |
| `uses_local_state` | функция читает/пишет module-local mutable global (напрямую или через local-зависимости) |
| `uses_tls` | функция использует TLS |
| `uses_guarded_static` | динамическая инициализация static local / guard |
| `uses_eh` | тело содержит EH-операции (`try`, `throw`, `catch`, ...) |
| `uses_varargs` | vararg-функция или `cir.va_start/va_arg/...` |
| `body_fingerprint` | стабильный hash тела без локаций/AST-атрибутов; для ODR |

## 5. Global summary

| Поле | Описание |
|---|---|
| `name` | symbol name |
| `type` | type ID |
| `linkage`, `visibility`, `sym_visibility` | как у функций |
| `constant` | `cir.global` помечен constant |
| `is_tls` | thread-local global (`tls_model`) |
| `has_dynamic_init_guard` | dynamic init guard для static local |
| `aliasee`, `comdat` | alias target / COMDAT group, если заданы |
| `has_initializer` | есть ли `initial_value` |
| `is_declaration` | true для декларации без определения |
| `initializer_kind` | `none`, `const_array`, `const_record`, `const_vector`, `global_view`, `zero`, `scalar`, `other` |
| `function_targets` | функции, адреса которых есть в инициализаторе (через `#cir.global_view`) |
| `function_target_order` | для exact array-of-function-pointers: цели в порядке слотов |
| `vtable_slots` | для `#cir.vtable`: массив групп, каждая — функции от address point в порядке слотов; пустая строка = не-функциональный слот |
| `global_targets` | глобалы, адреса которых есть в инициализаторе |
| `address_taken` | адрес глобала используется в CIR |

`function_targets` — множество целей (для анализа точности), а
`function_target_order` — плоский layout array-таблицы. Порядок нужен
`cir-apply-index`, чтобы заменить `table[index](...)` на `cir.switch` по
`index` и сохранить dense dispatch, который backend превращает в jump table.
Поле эмитится только когда каждый слот массива — прямой `#cir.global_view` на
функцию; для вложенных структур/векторов оно пустое. Например:

```json
{
  "name": "table",
  "type": "t8",
  "constant": true,
  "initializer_kind": "const_array",
  "function_targets": ["add", "sub"],
  "function_target_order": ["sub", "add"],
  "address_taken": true
}
```

### 5.1 Clone-safety facts

`uses_local_state`, `uses_tls`, `uses_guarded_static`, `uses_eh` и
`uses_varargs` — это консервативные факты для решения, можно ли импортировать
и инлайнить функцию. Mutable module-local state и TLS нельзя клонировать без
дублирования состояния; guarded static / EH / varargs требуют поддержки,
которой у inliner'а пока нет. Read-only static table (constant или локальный
глобал, который нигде не пишется и не escaped) считается безопасным.

`body_fingerprint` вычисляется по именам операций, ссылкам на символы и
значениям атрибутов с исключением `loc`/`ast`/`type_metadata`. Одинаковые
inline-тела в разных TU дают одинаковый fingerprint; различие тел — ODR
violation.

## 6. Type table

Каждый тип имеет локальный ID `tN` и поле `display` (короткая
человекочитаемая форма, не каноническая). Поля зависят от `kind`:

**record (`struct`/`union`):**

| Поле | Описание |
|---|---|
| `kind` | `struct` или `union` |
| `name` | имя записи; `<anonymous>` для безымянной |
| `incomplete` | неполный тип |
| `packed`, `padded` | layout-свойства |
| `is_class` | C++ class |
| `members` | type ID членов |
| `member_kinds` | `data`, `pad`, `bitfield`, ... |
| `layout` | `record_align`, `unadjusted_align`, `arg_passing_kind`, `has_trivial_dtor`, `transparent_union`, `flexible_array_member` |

**array:** `element` (type ID), `size`.
**function:** `inputs` (type IDs), `returns` (type IDs), `vararg`.
**pointer:** `pointee` (type ID).
**integer:** `width`, `signed`.
**bool/void:** только `kind`.
**other:** `kind: "other"`, `display` — усечённое представление.

Пример:

```json
{
  "id": "t13",
  "display": "struct Pair",
  "kind": "struct",
  "name": "Pair",
  "incomplete": false,
  "packed": false,
  "padded": false,
  "is_class": false,
  "members": ["t5", "t5"],
  "member_kinds": ["data", "data"],
  "layout": {
    "arg_passing_kind": "can_pass_in_regs",
    "has_trivial_dtor": true,
    "record_align": 4,
    "unadjusted_align": 4,
    "transparent_union": false,
    "flexible_array_member": false
  }
}
```

## 7. Call graph

```json
"call_graph": {
  "direct": [
    {"caller": "hello", "callee": "printf", "kind": "declaration"}
  ],
  "indirect": [
    {
      "caller": "dispatch",
      "loc": "loc(...)",
      "resolved": true,
      "targets": ["add", "sub"]
    }
  ]
}
```

`kind` для direct edges: `defined`, `declaration`, `unknown`.
`targets` отсортированы и уникальны. `resolved=false` означает, что пасс не
смог разрешить цель; это кандидат для межмодульного анализа.

Для межмодульного разрешения у indirect edge есть источники указателя:

| Поле | Описание |
|---|---|
| `global_sources` | имена глобалов, из которых загружается указатель (например, `table`) |
| `function_sources` | имена функций, адреса которых встретились в цепочке (например, `add`, `sub`, `foo`) |

Для virtual call (`get_virtual_fn(load(get_vptr(obj)))[slot]`)
дополнительно:

| Поле | Описание |
|---|---|
| `virtual` | true |
| `virtual_record` | статический класс (`Base`) |
| `virtual_slot` | индекс в vtable от address point |
| `virtual_fn_type` | полная сигнатура virtual call (с `this`) |

`cir-lto-index` использует `global_sources`/`function_sources`, когда
`resolved=false` или когда цель — лишь декларация: он ищет
определение глобала/функции в других summary и подставляет
`function_targets`/definition. Это позволяет разрешить вызов через таблицу,
определённую в другой TU. Virtual call разрешается отдельно:
`vtable_slots` других модулей дают closed-world кандидатов для promotion.

## 8. Type ID и межмодульный индекс

- ID **локальны для одного summary**; между TU нельзя сравнивать `t3 == t3`.
- Для именованных записей межмодульное сопоставление идёт по
  `(kind, name)` и/или структурному ключу.
- Для указателей/массивов/функций — по структурным ссылкам на ID.
- `display` — только для отладки, не использовать как ключ.

## 9. Версионирование

- `schema_version` увеличивается при **breaking changes**: переименование,
  удаление, изменение смысла поля.
- Добавление необязательных полей не меняет версию; потребители должны
  игнорировать неизвестные поля.
- Потребитель обязан отвергать неизвестный `schema` или `schema_version`
  (major).
- `producer_version` — информационный; не использовать для проверки
  совместимости.

## 10. Ограничения текущей версии

- Summary **per-module**; межмодульный анализ — следующий этап (`cir-lto-index`).
- `address_taken` консервативен: считается по `cir.get_global` и initializer'ам,
  а не по всей семантике C.
- В таблицу типов попадают типы из сигнатур, глобалов и `alloca`; типы,
  возникающие только в промежуточных операциях, могут отсутствовать.
- Разрешение косвенных вызовов — эвристическое (см. `resolveFunctionPointerTargets`).
- Safety-факты консервативны: mutable state определяется по linkage/written/
  escaped, а не по полному ModRef; varargs/EH/TLS блокируют import, а не
  анализируются точно.
- C++ vtables/шаблоны пока не имеют специальной обработки; comdat/ODR
  обрабатывается на уровне fingerprint'ов, без полного ODR type graph.

## 11. Следующий шаг

`cir-lto-index`:

1. читает по одному summary на TU;
2. строит общий call graph;
3. разрешает межмодульные indirect targets;
4. вычисляет alias/escape факты;
5. формирует per-module план (devirtualization/promotion/inlining hints).
