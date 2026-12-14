# CIR cross-module experiment rubric

This rubric grades the CIR summary/index pipeline on the 30-function corpus in
`corpus/`. It is designed to reward both **recall** (resolving calls that CIR
can prove) and **soundness** (not inventing targets), while keeping the
cross-module behavior reproducible.

The machine-readable version is `rubric.json` (weights, grade scale, critical
cap). The grader (`harness/grader.py`) instantiates the checks described below
from `corpus/manifest.json`; the weights and thresholds can be changed in
`rubric.json` without touching code.

## Grade scale

| Percent | Grade | Meaning |
| ---: | :---: | --- |
| 90–100 | A | Cross-module pipeline behaves as specified |
| 80–89 | B | Minor gaps in resolution or selection |
| 70–79 | C | Notable resolution or soundness gaps |
| 60–69 | D | Core cross-module behavior mostly missing |
| 0–59 | F | Pipeline does not run or produces invalid artifacts |

If a **critical** criterion (C1 build/pipeline, C2 summary schema, or C10
runtime semantics) has any failed check, the grade percent is capped at 59%
even when the weighted points are higher. The uncapped percentage is still
reported as `score.percent`; the grade uses `score.grade_percent`.

## Criteria overview

| ID | Criterion | Weight | Checks | Critical |
| --- | --- | ---: | ---: | :---: |
| C1 | Corpus builds and pipeline runs | 10 | 5 | yes |
| C2 | Per-TU summary schema and coverage | 10 | 5 | yes |
| C3 | Per-TU indirect-call resolution | 10 | 10 | no |
| C4 | Cross-module index resolution | 5 | 11 | no |
| C5 | Direct call graph and inline candidates | 5 | 16 | no |
| C6 | Soundness and negative controls | 10 | 5 | no |
| C7 | Bottleneck report contract | 5 | 4 | no |
| C8 | Determinism | 5 | 2 | no |
| C9 | Index applied to CIR | 10 | 5 | no |
| C10 | Runtime semantics preserved | 10 | 4 | yes |
| C11 | ThinLTO import and inlining | 10 | 7 | no |
| C12 | Iterative re-index and post-inline devirtualization | 5 | 4 | no |
| C13 | Linkage, ABI, internalization and reproducibility | 5 | 9 | no |

Each criterion is scored proportionally:

```
criterion_score = weight × passed_checks / total_checks
total_score     = sum(criterion_score)
percent         = 100 × total_score / sum(weights)
```

All checks are derived from JSON, not from CIR text, so they also function as
schema integration checks.

## C1 — Corpus builds and pipeline runs (10 points)

1. All 5 TUs compile with `clang -cc1 -fclangir -emit-cir` and the `.cir`
   files exist.
2. All 5 `cir-opt --cir-emit-summary` runs succeed and their outputs parse as
   JSON.
3. All 5 natural `cir-opt --cir-bottleneck-report` runs succeed and parse.
4. `cir-lto-index` succeeds and produces a parsed index.
5. The union of `is_declaration: false` functions across summaries is exactly
   the manifest's 30 functions — no missing and no unexpected definitions.

## C2 — Per-TU summary schema and coverage (10 points)

1. Every summary has `"schema": "cir-summary"`, `"schema_version": 1`,
   `"producer": "cir-emit-summary"`, a non-empty module name and the expected
   target triple.
2. Every manifest function is present as a definition and carries
   `signature.inputs` / `signature.returns` arrays.
3. Per-module call-graph edge counts agree with the sum of per-function
   `direct_calls` / `indirect_calls` statistics, and the corpus totals are 14
   direct and 14 indirect edges.
4. `tables.c` knows `exported_table`'s initializer targets `{add, sub}`;
   `app.c` sees only a declaration — no initializer and no targets.
5. Every summary has a non-empty type table, and `tables.c` exposes
   `struct dispatch_table` with members and a record layout.

## C3 — Per-TU indirect-call resolution (10 points)

Ten calls are expected to resolve inside their own TU:

| Caller | Expected targets |
| --- | --- |
| `local_table_dispatch` | `add`, `mul`, `sub` |
| `chooser_dispatch` | `add`, `sub` |
| `dispatch_exported` | `add`, `sub` |
| `dispatch_struct` | `mul`, `sub` (through `get_element(get_member(@dt))`) |
| `dispatch_via_local_copy` | `add`, `sub` |
| `dispatch_local_static` | `add`, `mul` |
| `callback_table_local` | `id`, `neg` |
| `local_callback` | `id`, `neg` |
| `support_local_ptr` | `add` |
| `app_addr_taken` | `foo_addr` |

One check per call: the summary edge must be `resolved: true` and its target
name set must equal the expected set exactly. Extra targets fail the check.

## C4 — Cross-module index resolution (5 points)

Eleven calls are expected to resolve at index time, including the six whose
targets are defined in another TU. One check per call verifies:

- `resolved: true`;
- the resolution mode matches the manifest
  (`within_module`, `cross_module_target`, or `cross_module_global`);
- the target set matches exactly, including the **module** of each target;
- `newly_resolved` matches;
- `targets_exact` matches: the index must promote the two tables that are
  structurally complete but externally mutable (`dispatch_exported`,
  `dispatch_via_local_copy`) and the cross-module `app_table_dispatch` to
  exact only because every summary agrees the table is never written and its
  address never escapes.

The flagship check is `app_table_dispatch`: per-TU unresolved, then resolved
by the index to `add`/`sub` in `arith.c` through the `exported_table`
definition in `tables.c`, with `resolution: "cross_module_global"` and
`newly_resolved: true`.

## C5 — Direct call graph and inline candidates (5 points)

- 14 checks, one per direct call: the index edge exists, its `kind` is
  `intra_module`, `cross_module_defined` or `external_unresolved` as implied by
  where the callee is defined, and cross-module edges name the correct
  `callee_module`.
- One check: the union of `inline_candidates` across module plans equals the
  grader's expected set. The expected set is computed from index symbol facts
  and the configured threshold: a cross-module direct callee qualifies iff it
  is clone-safe (no local mutable state, TLS, guarded static, EH or varargs,
  and not `no_inline`) and `ops <= inline_threshold`. With the corpus default of 40
  ops this is `foo_small`, `make_unary`, `apply_unary` and the pure
  address-taken `foo_addr`. `foo_large` is excluded because it has 57 ops;
  stateful functions would be excluded by the safety facts.
- One check: calls to callees with no definition (here `ext_clamp`) appear in
  each plan's `unresolved_external_calls`.

## C6 — Soundness and negative controls (10 points)

Three calls must remain unresolved in **both** the summary and the index:

| Caller | Why it is opaque |
| --- | --- |
| `apply_unary` | callee arrives as a function-pointer parameter |
| `support_dispatch` | callee loaded from a zero-initialized global slot |
| `app_make_unary` | function pointer returned by a call in another TU |

Each gets one check: `resolved: false`, an empty target list, and
`targets_exact: false` at both stages. Fabricating a target is worse than
leaving the call unresolved, so this criterion is weighted independently of
recall.

Two additional checks:

- no external function or global is reported with `multiple_definitions`;
- every target of a resolved indirect call has exactly one definition in the
  index (no target is backed by an ambiguous or missing symbol).

## C7 — Bottleneck report contract (5 points)

1. Natural-mode aggregates are internally consistent: per-file
   `defined_functions`, `functions_with_bottlenecks` and
   `analysis_limited_functions` match the function arrays; each aggregate
   equals the sum of the per-function fields; points-to buckets sum to the
   load count; corpus totals match the manifest (30 functions, 14 indirect
   calls, 5 unresolved, 6 external calls, 18 pointer loads / 18 unknown,
   20 flagged functions).
2. Per-function flags follow the summary facts: `unresolved_indirect_call`
   iff the summary has unresolved indirect calls, `external_calls` iff it has
   external calls, `large_function` iff `ops >= 1000`, `analysis_limit` iff
   `ops > 5000`, and `points_to_unknown` iff the report's own points-to
   numbers satisfy `loads > 0 && unknown * 2 >= loads`.
3. Large-function stress mode (`large-function-ops=1`) flags all 30 defined
   functions.
4. Analysis-limit stress mode (`max-function-ops=1`) marks all 30 functions
   as analysis-limited and reports zero pointer loads (points-to analysis is
   skipped above the limit).

The stress runs verify the report's option plumbing and aggregate arithmetic;
they are not performance measurements.

## C8 — Determinism (5 points)

1. Re-emitting every per-TU summary produces byte-identical files.
2. Re-running the index on the same summaries produces a byte-identical
   index.

## C9 — Index applied to CIR (10 points)

`cir-opt --cir-apply-index` consumes the index plan and rewrites only the
calls marked `targets_exact`. Five checks:

1. Every module produced an apply-statistics file.
2. Exactly the 11 exact resolved calls were transformed (no missing, no
   unexpected transformations).
3. The transformation kind matches target cardinality: one target → `direct`,
   several targets → `guarded` or `switch`.
4. The transformed target lists match the index plan.
5. The 3 unresolved calls were left untouched, with reason `unresolved`.

`direct` replaces the indirect call in place. `guarded` emits a chain of
`cir.cmp eq` against the `cir.get_global` address of each target, a direct
`cir.call` per arm, a result slot for non-void calls, and `cir.unreachable` in
the final arm. When the call operand is a load from an exact function-pointer
array slot, `switch` preserves the dispatch shape with a `cir.switch` on the
array index; the backend can lower it to a jump table. Target declarations
missing from the module are materialized from the type spelling carried by the
index; targets with local linkage in another module are skipped (import is a
later stage).

## C10 — Runtime semantics preserved (10 points)

The driver in `program/main.c` calls every corpus function that is safe to
execute (all except `support_dispatch`, which dispatches through the
zero-initialized `support_slot`). Four checks:

1. The baseline native executable exits successfully.
2. Its output matches the golden checksum recorded in the manifest
   (`2594305678`).
3. The optimized executable — corpus objects lowered from transformed CIR,
   linked against the same driver — exits successfully.
4. Baseline and optimized output are byte-identical.

This makes the rubric able to reject a transformation that resolves calls but
changes observable behavior.

## C11 — ThinLTO import and inlining (10 points)

`cir-opt --cir-import-index` consumes the index import list, parses the source
CIR modules and clones the dependency closure into the caller module. Seven
checks:

1. Import statistics are present, no candidate is skipped, and the function
   count matches the manifest.
2. The imported function set, source modules, `__cir_import_<module>_<name>`
   clone names and `root` flags match.
3. The internal dependency `small_bias` is imported and renamed.
4. External dependencies are materialized as declarations — here `id`.
5. Direct calls in the importing module are redirected to the local clones
   (3 calls in `app.c`); intra-module calls such as
   `support_apply_direct → foo_small` are not treated as redirects.
6. The post-inline summary shows that all imported definitions are gone, no
   call to an original import candidate remains, and the renamed internal
   global still exists for the inlined body.
7. Inlining exposes a new resolvable indirect target: the post-inline
   `app_apply_unary` call resolves exactly to `neg`.

The import pass strips `no_inline` from clones and gives them internal
linkage, so the generic MLIR inliner (using the CIR inliner interface) can
inline them. After `--inline --symbol-dce`, the clones disappear while
`__cir_import_support_small_bias` survives because the inlined `foo_small`
body reads it. Inlining also exposes a new per-TU resolution: the post-inline
`app_apply_unary` indirect call resolves to `neg`.

## C12 — Iterative re-index and post-inline devirtualization (5 points)

After import/inlining, the harness re-emits summaries and builds a second
index from them. Four checks:

1. The post-inline index resolves exactly one indirect call, the exposed
   `app_apply_unary → neg`, with `targets_exact: true`.
2. The second `cir-apply-index` devirtualizes exactly that call into a direct
   call; `app_make_unary` is skipped as unresolved.
3. The final CIR (after apply and CIR cleanup) contains a direct
   `app_apply_unary → neg` call and no indirect call for that function.
4. The negative control `app_make_unary` remains unresolved in the final
   summary.

This criterion verifies that inlining feeds back into the analysis instead of
being a dead-end transformation. The final CIR also runs
`cir-simplify`, `cir-canonicalize` and `cir-hoist-allocas` before lowering.

## C13 — Linkage, ABI, internalization and reproducibility (5 points)

Nine checks:

1. The index reports `abi_compatible: true`; all summaries agree on triple,
   target ABI, language, size/int widths and named record layouts.
2. `mul` is a weak definition (`strong_definitions: 0`,
   `weak_definitions: 1`), the prevailing definition is `arith.c`, and the
   symbol is not ambiguous.
3. The `support.c` plan internalizes exactly `support_dispatch` (function) and
   `support_slot` (global) — the hidden symbols with a unique definition and
   no cross-module references.
4. `cir-internalize-index` applies the plan: 1 function + 1 global, no skips.
5. The final summary reports `internal` linkage for both symbols.
6. Hidden `foo_large` is referenced from `app.c`, so it is marked
   `cross_module_referenced` and is not internalized.
7. Index module records carry stable IDs that match the summary labels, and
   plans refer to modules by ID rather than by absolute path.
8. With the corpus profile, `profile_guided` is true and every import
   candidate has a positive call count (cold candidates are rejected).
9. The per-TU cache accounts for every module (`hits + misses == modules`),
   whether the run is cold or warm.

Aliases, `available_externally` and comdat are covered by a separate index
lit test: aliases are marked `is_alias` and never imported, an
`available_externally` function keeps an `optimization_definition` but no
prevailing link definition, and C++ inline functions expose their comdat.

The pass also resets the CIR global visibility to default: LLVM requires
default visibility for local linkage. A separate lit test covers the verifier:
ABI-triple and record-layout mismatches, weak-vs-strong resolution, duplicate
strong definitions, and hidden-symbol candidate selection.

## Reading `results.json`

`out/latest/results.json` contains:

- `score`: points, max points, percent, grade percent, grade and label,
  critical-failure flag and cap;
- `criteria`: per-criterion weight, passed/total checks, score and the full
  list of checks with `id`, `description`, `passed` and `detail`;
- `metrics`: actual counts (defined functions, direct/indirect edges,
  resolution/kinds histograms, exact target sets, inline candidates,
  devirtualization counts, imported functions/globals/declarations,
  redirected calls, post-inline cleanup, second-index/apply counts, final
  direct/indirect state, ABI/weak/internalization counts, profile-guided
  import, cache hits, runtime match, bottleneck totals);
- `failures`: a flat list of failed checks for quick triage;
- `determinism`: byte-equality results for summaries and index;
- `commands`: every tool invocation with exit status and duration, so a run
  can be reproduced or bisected.

`out/latest/report.md` is the same information rendered as a scorecard.

## Maintaining the rubric

- Adjust weights or the grade scale in `rubric.json`; no code changes needed.
- To add a check, extend the corresponding `check_cN` method in
  `harness/grader.py` and the criterion's `summary` in `rubric.json`.
- Keep negative controls separate from recall checks: a pipeline that resolves
  nothing should score poorly on C3/C4 but can still pass C6.
- When the corpus changes, update `corpus/manifest.json` first. The grader
  intentionally treats the manifest as the ground truth and does not infer
  expectations from the implementation.
