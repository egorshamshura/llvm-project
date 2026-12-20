# CIR cross-module experiment

A self-contained harness, rubric and 30-function corpus for evaluating the CIR
cross-module pipeline that lives in `clang/lib/CIR/Dialect/Analysis`,
`clang/lib/CIR/Dialect/Transforms` and `clang/tools/cir-lto-index`.

The experiment answers ten questions on every run:

1. Does the per-TU summary recover typed function-pointer targets that LLVM IR
   loses with opaque pointers?
2. Does the cross-module index turn unresolved per-TU calls into resolved ones
   using summaries from other translation units?
3. Are those resolutions marked exact only when the underlying storage cannot
   change?
4. Are inline candidates selected by the documented rule (cross-module,
   clone-safe, at or below the operation threshold)?
5. Does `cir-apply-index` rewrite exactly the exact calls and leave unresolved
   ones untouched?
6. Does import resolve the dependency closure of each candidate, rename
   internal symbols, materialize external declarations and inline the clones?
7. Does re-indexing after inlining expose and devirtualize new targets?
8. Are summaries ABI-compatible, are weak definitions, aliases,
   `available_externally` and comdat handled conservatively, and are hidden
   symbols internalized only when safe?
9. Are plans reproducible (stable module IDs), profile-guided and cached?
10. Does the rewritten CIR still produce the same observable behavior as the
    native baseline?

## Layout

```
experiments/cir-lto/
├── README.md
├── rubric.md                 # human-readable rubric
├── rubric.json               # weights, grade scale, critical-failure cap
├── corpus/
│   ├── corpus.h              # shared declarations (no system headers)
│   ├── arith.c               # 6 functions: local tables, local slots, direct calls
│   ├── tables.c              # 6 functions: exported table, struct table, local copy
│   ├── callbacks.c           # 6 functions: callback argument, local slots, factory
│   ├── support.c             # 6 functions: small/large/address-taken callees
│   ├── app.c                 # 6 functions: cross-module consumers
│   ├── manifest.json         # ground truth for all 30 functions
│   └── profile.json          # profile-guided import call counts
├── program/
│   └── main.c                # deterministic runtime driver + ext_clamp
├── harness/
│   ├── run_experiment.py     # clang -fclangir-lto pipeline → artifacts → run → grade
│   └── grader.py             # rubric checks and score computation
├── scale/
│   ├── programs.json         # four real MiBench programs, 22 TUs
│   ├── run_scale.py          # Stage 4.1 scale harness + metrics/triage
│   └── README.md             # pipeline, results, findings
└── out/latest/               # generated artifacts (gitignored)
    ├── cir/                  # per-TU CIR
    ├── summaries/            # cir-summary v1 JSON (plus repeat/ for determinism)
    ├── bottleneck/           # natural, large-stress and analysis-limit reports
    ├── index.json            # cir-lto-index output
    ├── optimized/            # CIR after cir-apply-index
    ├── apply/                # per-module apply statistics
    ├── imported/             # CIR after cir-import-index
    ├── inlined/              # CIR after --inline --symbol-dce
    ├── import/               # per-module import statistics
    ├── summaries_post/       # summaries re-emitted after inlining
    ├── index_post.json       # index built from the post-inline summaries
    ├── postapply/            # CIR after the second apply-index
    ├── apply_post/           # second-apply statistics
    ├── internalized/         # CIR after cir-internalize-index
    ├── internalize/          # per-module internalization statistics
    ├── final/                # internalized CIR after simplify/canonicalize
    ├── summaries_final/      # summaries of the final CIR
    ├── objects/              # objects lowered from final CIR
    ├── bin/                  # baseline and optimized executables
    ├── results.json          # machine-readable score + checks + metrics
    └── report.md             # human-readable scorecard

experiments/cir-lto/.cache/   # content-addressed per-TU artifact cache
```

## Quick start

Build `clang`, `cir-opt`, `cir-lto-index` and `cir-lto` as usual, then:

```bash
python3 experiments/cir-lto/harness/run_experiment.py
```

Default assumptions: `<repo>/build` contains the binaries, the corpus is
`experiments/cir-lto/corpus`, and results go to
`experiments/cir-lto/out/latest`.

Useful options:

```bash
# another build tree, another output directory
python3 experiments/cir-lto/harness/run_experiment.py \
    --build-dir /path/to/build --out /tmp/cir-run --force

# override the inline threshold (the grader derives the expected candidate set)
python3 experiments/cir-lto/harness/run_experiment.py --inline-threshold 60

# use as a regression gate: exit status 2 below 90%
python3 experiments/cir-lto/harness/run_experiment.py --fail-under 90

# profile-guided imports and cache control
python3 experiments/cir-lto/harness/run_experiment.py --profile corpus/profile.json
python3 experiments/cir-lto/harness/run_experiment.py --no-cache
```

CIR is emitted at `-O2`: CIRGen then does not mark every function
`optnone/no_inline` as it does at `-O0`, so source-level `noinline` attributes
survive and are respected by the inliner instead of being stripped by import.

The scripts use the ThinLTO-style driver launch:

```bash
# Per-TU CIR (like clang -flto=thin -c)
build/bin/clang -O2 -fclangir-lto -c corpus/app.c -o app.o
# Full cross-module pipeline + link (like clang -flto=thin)
build/bin/clang -O2 -fclangir-lto -fclangir-lto-import app.o ... -o prog
```

The harness compiles corpus TUs with `clang -O2 -fclangir-lto -S` (text CIR)
for pass-level inspection, emits summaries/bottleneck reports, then runs one
`clang -fclangir-lto` link invocation over the corpus CIR files and the native
`main.o`. That driver invocation runs summaries, devirtualization,
import/inlining, internalization, cleanup, object lowering and linking; the
harness copies the resulting artifacts back into the layout above and grades
them. Flattening (`--cir-flatten-cfg`/`--cir-goto-solver`) is required because
the generic MLIR inliner only rewrites terminators of top-level blocks; real C
functions often return early from nested `cir.scope`/`cir.if` regions.

## Baseline result

With the pipeline at the time of writing, the corpus scores **100/100 (A)**:

| Stage | Result |
| --- | --- |
| Defined functions | 30 |
| Direct call edges | 14 (8 intra-module, 5 cross-module, 1 external) |
| Indirect call edges | 14 |
| Per-TU summary | 10 resolved, 4 unresolved |
| Cross-module index | 11 resolved, 3 unresolved, 1 newly resolved |
| Resolution modes | 4 within-module, 6 cross-module target, 1 cross-module global |
| Exact target sets | 11 of 11 resolved calls |
| Inline candidates | 3 (`foo_small`, `make_unary`, `apply_unary`) |
| Applied to CIR | 11 calls: 2 direct + 9 guarded; 3 unresolved untouched |
| Imported | 3 functions + 1 internal global; 1 declaration; 3 redirected calls |
| Inlined | 3 clones removed; renamed `small_bias` clone survives |
| Post-inline summary | `app_apply_unary` indirect call resolves to `neg` |
| Second index/apply | 1 new exact call devirtualized: `app_apply_unary → neg` |
| Final CIR | direct call to `neg`; `app_make_unary` remains unresolved |
| Linkage | `mul` is a weak definition with a deterministic prevailing definition |
| Aliases / available_externally | recognized and never imported as bodies; available_externally keeps an optimization representative only |
| Comdat | C++ `linkonce_odr` inline functions keep their comdat group |
| ABI | module facts and record layouts are checked to agree across all summaries |
| Internalization | 1 hidden function (`support_dispatch`) + 1 hidden global (`support_slot`); hidden `foo_large` is excluded because `app.c` references it |
| Module IDs | index plans refer to `arith`, `support`, ... instead of absolute paths |
| Profile-guided import | `foo_small` (50), `apply_unary` (30), `make_unary` (20); cold candidates rejected |
| Cache | content-addressed per-TU CIR/summary/bottleneck cache; warm run is ~1.4s |
| CIR cleanup | simplify, canonicalize and hoist-allocas on the final CIR |
| Runtime | baseline and optimized both print `2594305678` |
| Bottleneck report | 20 of 30 functions flagged in natural mode |
| Determinism | summaries and index are byte-identical on repeat |

The single `cross_module_global` edge is the flagship case: `app.c` sees only
`extern binop_fn exported_table[2]` and cannot resolve the call; `tables.c`
knows the initializer `{add, sub}`; the index joins the two summaries, proves
that no module writes or leaks the table address, resolves the call to
`add`/`sub` in `arith.c`, and marks it exact. `cir-apply-index` then rewrites
`app_table_dispatch` into a two-arm comparison chain of direct calls, while
`app_make_unary` and the other opaque cases stay indirect.

The 9 guarded rewrites keep the original target set exact but still compare the
loaded pointer against each target before calling it; the final arm is
`cir.unreachable`. The 2 single-target calls (`support_local_ptr`,
`app_addr_taken`) become plain direct calls. `dispatch_struct` exercises the
`get_element(get_member(@dt))` shape: the resolver follows the member chain,
proves the record initializer complete, and devirtualizes the call to
`mul`/`sub`.

Import/inlining then works on the index import list: `app.c` imports
`foo_small` (from `support.c`), `make_unary` and `apply_unary` (from
`callbacks.c`). The import pass follows the closure of those bodies: the
file-static `small_bias` used by `foo_small` is imported and renamed to
`__cir_import_support_small_bias`; `id` is materialized as an external
declaration; the three call sites are redirected to the local clones. Clones
get internal linkage and lose `no_inline`, so the MLIR inliner removes them
while the renamed global survives. Inlining exposes a new fact in the
post-inline summary: `app_apply_unary`'s remaining indirect call resolves to
`neg`.

## Corpus map

| TU | Functions | Patterns |
| --- | --- | --- |
| `arith.c` | `add`, `sub`, `mul`, `local_table_dispatch`, `chooser_dispatch`, `arith_wrapper` | intra-TU table, local-slot union `{add, sub}`, direct calls, weak `mul` |
| `tables.c` | `dispatch_exported`, `dispatch_struct`, `dispatch_via_local_copy`, `pick_op`, `dispatch_local_static`, `tables_driver` | exported function-pointer table, struct-member table, copy through a local slot |
| `callbacks.c` | `id`, `neg`, `apply_unary`, `local_callback`, `callback_table_local`, `make_unary` | callback parameter (negative control), local-slot union, static table, function-pointer factory |
| `support.c` | `foo_small`, `foo_large`, `foo_addr`, `support_dispatch`, `support_apply_direct`, `support_local_ptr` | small/large/address-taken callees, hidden zero-initialized global slot, internal `small_bias` import dependency, external call |
| `app.c` | `app_table_dispatch`, `app_call_small`, `app_call_large`, `app_addr_taken`, `app_make_unary`, `app_apply_unary` | cross-module global table, cross-module direct calls, address-taken exclusion, callback exchange |

`program/main.c` is not part of the 30-function manifest: it is the runtime
driver. It defines `ext_clamp` (the corpus only declares it), calls every
function that is safe to execute, and prints one deterministic checksum.
`support_dispatch` is skipped because it would call the zero-initialized
`support_slot`.

The three deliberate negative controls are:

- `apply_unary`: the callee arrives as a function-pointer parameter;
- `support_dispatch`: the callee is loaded from a zero-initialized global;
- `app_make_unary`: the function pointer is returned by a call in another TU.

They must stay unresolved. Fabricating a target for any of them is a
soundness failure, which the rubric scores separately from recall.

## Ground truth and grading

`corpus/manifest.json` is the single source of truth:

- 5 modules and exactly 30 defined functions;
- 14 direct calls with their expected index kind;
- 14 indirect calls with the expected per-TU resolution, index resolution,
  target names, `newly_resolved` flag and `targets_exact` bit;
- expected apply counts (2 direct, 9 guarded, 3 unresolved untouched);
- the import ground truth: 3 functions, 1 internal global, declaration `id`,
  3 redirected calls, no skipped candidates, importing module `app.c`;
- the post-inline ground truth: the second index resolves exactly one call
  (`app_apply_unary → neg`), the second apply turns it into a direct call,
  and `app_make_unary` remains unresolved;
- the linkage ground truth: weak `mul`, hidden `support_dispatch`,
  `support_slot` and `foo_large`, the expected internalization plan, and the
  cross-module-referenced symbol that must not be internalized;
- the profile (`corpus/profile.json`) that keeps all three import candidates
  hot and exercises the cost model;
- the golden runtime checksum (`2594305678`);
- expected aggregate metrics and bottleneck configurations.

The grader (`harness/grader.py`) instantiates concrete checks from those
fields; `rubric.json` only controls weights and the grade scale. Inline
candidates are not hardcoded: the grader computes the expected set from the
summary's `address_taken`, `ops` and the configured threshold, then compares it
with the index plan.

Scoring is proportional per criterion (passed checks / total checks × weight)
and sums to 100 points. C1 (build), C2 (summary schema) and C10 (runtime
semantics) are critical: if any of them has a failed check, the grade is capped
at 59% (F) even if the weighted points are higher. See `rubric.md` for the full
check list.

## Stage 4.1: scale harness on real programs

`scale/` runs the same pipeline on real multi-TU MiBench C programs instead of
the synthetic corpus. The first manifest covers 22 TUs:

| Program | TUs | Focus |
|---|---:|---|
| `basicmath_large` | 4 | large arithmetic functions, `libm`, floating output |
| `fft` | 3 | small cross-TU helpers, `libm` |
| `blowfish_bftest` | 7 | large cross-TU crypto functions, old K&R C |
| `bitcount` | 8 | static function-pointer table with six cross-TU targets |

```bash
# conservative threshold (scale-harness default 40)
python3 experiments/cir-lto/scale/run_scale.py \
    --out experiments/cir-lto/scale/out/threshold-40

# real-sized functions
python3 experiments/cir-lto/scale/run_scale.py --inline-threshold 300

# fast triage
python3 experiments/cir-lto/scale/run_scale.py \
    --only bitcount --repeats 1
```

Both runs currently pass all four programs with matching output. At threshold
40 the pipeline imports 2 functions; at threshold 300 it imports 12 functions
+ 3 globals, redirects 23 calls, and devirtualizes bitcount's seven-target
cross-TU table call (six of those pure targets are imported after
devirtualization). Final indirect call count is zero in all programs. Runtime
is flat (roughly 1.00x; blowfish is below the 10 ms noise floor); native build
time is 1.7 s versus 6.0–6.4 s for the full CIR pipeline, and bounded inlining
keeps object `.text` at or below native instead of the 2.1x blowfish bloat
seen with the unlimited inliner. The scale run found two bugs fixed in Stage
4.2: private `.str` globals (`cir_private`) were mistaken for strong
definitions, and the inliner needed flattening for early returns. See
`scale/README.md` for the full metrics, triage, and next experiments.

## Stage 4.2: clone safety, aliases, COMDAT and production programs

Stage 4.2 closes the correctness gaps that the first scale run exposed:

- `cir-summary` now records `uses_local_state`, `uses_tls`,
  `uses_guarded_static`, `uses_eh`, `uses_varargs` and a location-free
  `body_fingerprint` per function, plus `is_tls`/`has_dynamic_init_guard` per
  global. Local state facts propagate through local-linkage dependencies.
- The index rejects import candidates that would duplicate mutable state or
  copy unsupported control flow: `local_state`, `tls`, `guarded_static`, `eh`,
  `varargs`, `no_inline`, and `closure_budget`. Pure address-taken functions
  are now importable; the clone never escapes and cannot duplicate state.
- Function aliases resolve to their aliasee for the imported body while the
  call site is redirected from the alias spelling. Global aliases resolve to
  the aliasee table for devirtualization. `available_externally` bodies are
  usable as optimization representatives.
- C++ COMDAT symbols are grouped in `comdat_groups` with a deterministic
  representative and `odr_consistent`; `body_fingerprint` detects differing
  inline bodies. COMDAT symbols are excluded from internalization.
- Import budgets charge the local dependency closure, not just the root's
  operation count. The harness also bounds the MLIR inliner with
  `--inlining-threshold=100` and runs `--cir-flatten-cfg --cir-goto-solver`
  before inlining, which keeps real-program code size under control. The CIR
  inliner interface itself refuses vararg and EH callables, because moving
  `va_start`/landing pads into a different caller is not supported.
- ABI compatibility ignores anonymous records and named records without a
  layout; both produced false mismatches after import/inlining on real code.

Production-style benchmarks live in `scale/programs-production.json` (33 TUs):

| Program | TUs | Input | Result |
|---|---:|---|---|
| `bzip2` 1.0.8 | 8 | generated 4 MiB, stdin, `bytes` compare | pass; 5 imports; `.text` 99.7 -> 101.9 KiB |
| `zlib` 1.3.1 minigzip | 16 | generated 4 MiB, stdin, `bytes` compare | pass; 23 imports; `.text` 90.7 -> 110.3 KiB |
| `lz4` 1.9.4 CLI | 9 | generated 4 MiB, stdin, `bytes` compare | pass; 93 imports; `.text` 217.3 -> 131.2 KiB |

All three produce byte-identical compressed streams. Runtime is flat (~1.00x;
these are short compression workloads), native build time is 9.45 s versus
33.81 s for the full CIR pipeline, and the CIR objects are 1.02x / 1.22x /
0.60x the native `.text` sizes. Lua 5.4.7 is kept in `programs-heavy.json` as a
33-TU stress case: with Stage 4.2 rules it passes with identical output but
imports 222 functions, grows `.text` 239 KiB -> 1.01 MiB (4.3x) and slows from
1.12 s to 1.66 s (0.68x). It is not part of the pass/fail production suite; it
shows that static import selection needs a hotness model for large programs.

```bash
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-production.json \
    --inline-threshold 40 --inlining-threshold 100 \
    --out experiments/cir-lto/scale/out/production
```

## Stage 4.3: performance attribution

`scale/PERFORMANCE.md` compares native separate compilation, native LTO,
CIR devirt-only, CIR full import and profile-guided import on a 32 MiB input.

| Program | native sep | native LTO | CIR devirt | CIR full | CIR profile |
|---|---:|---:|---:|---:|---:|
| bzip2 | 2.021 s | 2.135 s | **1.855 s** | 1.927 s | 2.033 s |
| zlib | **0.892 s** | 0.911 s | 1.033 s | 1.048 s | 0.976 s |
| lz4 | **0.802 s** | 0.783 s | 0.844 s | 0.888 s | 0.898 s |

The clearest CIR-specific win is hot devirtualization: bitcount at 50M
iterations is 1.915 s with devirt-only vs 1.976 s without devirt and 2.016 s
native (~3–5%). Importing the six targets at threshold 300 regresses to
2.189 s. On production compression, import is a net loss: devirt-only is
smaller and faster than the full pipeline. Profile-guided import reduces
imports 121 -> 50 and code size, but does not beat devirt-only on runtime.

Practical conclusion: make devirt-only the production default, keep import
opt-in, and add a hotness/cost model that imports only small hot callees.
The CIR backend gap (bzip2 faster, zlib/lz4 slower) is larger than the native
LTO headroom on these workloads.

```bash
# devirt-only production baseline
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-production.json \
    --skip-import --repeats 7 \
    --out experiments/cir-lto/scale/out/production-devirt

# profile-guided import
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-production.json \
    --profile-dir experiments/cir-lto/scale/profiles \
    --hot-inline-threshold 3000 --hot-closure-budget 1000 \
    --inline-threshold 40 --inlining-threshold 100 \
    --out experiments/cir-lto/scale/out/production-profile-hcb
```

## Adding corpus coverage

1. Add the function to a `corpus/*.c` file and to the module's function list in
   `corpus/manifest.json`.
2. Add direct and/or indirect expectations to the manifest, including the
   expected `targets_exact` bit.
3. Update `expectations` and, if the function changes aggregate counts, the
   corresponding expected values; resolved calls also change the expected
   apply counts in `expectations.apply`.
4. If the function can become an import candidate, update the `import` block:
   expected roots, internal globals, declarations, redirect count and the
   importing module. If inlining exposes a new exact call, update
   `post_apply` with the caller, target, resolved/transformed counts and the
   remaining unresolved negative controls.
5. If the function or a global exercises linkage/visibility, update the
   `linkage` block with the weak definition, hidden symbols and the expected
   internalization plan.
6. Call the new function from `program/main.c` if it is safe to execute, then
   refresh the golden checksum.
7. Run the harness. If the pipeline legitimately cannot resolve something,
   encode it as an unresolved expectation and document it as a known gap
   instead of weakening the check.

Keep at most one call site per `(caller, callee)` direct pair and at most one
indirect call per function: the manifest and grader match edges by
caller/callee, while the summary deduplicates direct edges but counts every
call site in per-function statistics.

## Known limitations of the corpus

- The resolver follows `get_element`/`get_member`/cast/stride chains from a
  load back to a global initializer. Tables reached through a pointer that is
  loaded from another global, or through an unknown call, still stay
  unresolved by design.
- The corpus does not probe flow-sensitive invalidation (for example a local
  slot overwritten by an unknown value after a known store). The resolver is
  flow-insensitive, so such a case would be a precision probe rather than a
  soundness check.
- The bottleneck stress modes (`large-function-ops=1`, `max-function-ops=1`)
  validate the report's own contract. They are not performance measurements.
- `cir-apply-index` trusts `targets_exact`: a guarded chain ends in
  `cir.unreachable`, so an analysis bug would be a miscompile. C10 exists to
  catch that on the corpus, but exactness itself is proved by the summary and
  index rules, not re-proved by the pass.
- Import selects only direct-call candidates from the index. Indirect-call
  targets with local linkage are not imported directly; they are pulled in by
  the dependency closure of an imported function. Address-taken pure functions
  are importable; functions with local mutable state, TLS, guarded static, EH,
  varargs or `no_inline` are rejected.
- The import threshold is an operation-count cutoff, not a hotness model. The
  index charges the local dependency closure against `import-budget`, and the
  harness bounds MLIR inlining with `--inlining-threshold`; without these,
  small wrappers can drag whole libraries into every module.
- The iterative loop runs one post-inline index/apply round, not a fixed
  point. The CIR cleanup passes simplify control flow but do not promote
  allocas or run a full CIR optimization pipeline.
- External definitions are not imported; their declarations are materialized
  and the link step resolves them. Importing them is only necessary when
  inlining through them is required.
- Internalization is the safe subset: hidden symbols with a unique prevailing
  definition and no cross-module references or outside address-takes. It does
  not rename symbols, so hidden symbols referenced from another module are
  left external.
- Aliases are used for direct/indirect targets, import and global-table
  resolution; aliases to arbitrary expressions or section aliases are not
  modeled. `available_externally` is usable as an optimization body, but the
  harness does not verify that a link-time strong definition exists.
- COMDAT/ODR handling is diagnostic: groups carry a deterministic
  representative and body fingerprints, but a full ODR type graph is not
  built. COMDAT symbols stay out of internalization.
- The ABI check covers triple, target ABI, language, size/int widths and
  named record layouts with a layout; anonymous and layout-less records are
  not compared. It does not compare full type graphs or debug info.
- TLS, EH, guarded statics and varargs are rejected from import rather than
  modeled; this is safe but conservative.
- The cache is per-TU and content-addressed; import still parses each source
  module referenced by the import list rather than lazily loading individual
  functions. The harness is the reference driver; a standalone `cir-lto`
  binary/cache service is not implemented.
- Index module records keep the absolute summary path for diagnostics, but
  plans and symbol references use stable module IDs; compare runs on the same
  checkout when diffing paths.
