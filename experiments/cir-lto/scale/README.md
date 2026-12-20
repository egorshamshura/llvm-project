# CIR scale harness: MiBench, production and dispatch programs

This directory runs complete, real multi-TU C and C++ programs through the
same CIR cross-module pipeline as the 30-function harness, then compares the
CIR build with a conventional native `-O2` build and a native LTO reference.
The goals are:

- validate the pipeline on code that was not written for it (system headers,
  math library, old K&R C, large functions, function-pointer tables, COMDAT,
  aliases, TLS and state);
- collect devirtualization/import/inlining and runtime/code-size evidence;
- surface pipeline bugs that the synthetic corpus cannot expose;
- measure where cross-module optimization can actually beat separate
  compilation, and where it is neutral or harmful;
- keep enough stage detail to triage every failure.

Benchmark sources are external inputs. All build products live under `--out`;
executables run with the per-program `run/` directory as cwd.

## Manifests

| Manifest | Programs | TUs | Role |
|---|---:|---:|---|
| `programs.json` | 4 MiBench | 22 | Stage 4.1 scale/evidence, old K&R C, cross-TU table |
| `programs-production.json` | bzip2, zlib, lz4 | 33 | production-style compression workloads, stdin + binary output |
| `programs-dispatch.json` | dispatch-c, dispatch-cxx, iface, skew, skew-ternary | 20 | Stage 4.4b/4.6 callback and virtual-dispatch workloads |
| `programs-branchy.json` | branchy_select, select_friendly | 4 | Stage 4.7/4.8 branch-vs-select parity and profitability |
| `programs-pipeline.json` | call_pipeline, call_pipeline_medium | 12 | hot cross-TU direct-call import (ThinLTO headroom; tiny and medium stages) |
| `programs-mibench-extra.json` | adpcm, patricia, qsort, dijkstra, gsm, jpeg_cjpeg | 61 | additional MiBench whole-program/audio/image workloads (Stage 5.5) |
| `programs-heavy.json` | Lua 5.4.7 | 33 | heavy interpreter stress case; not in the pass/fail production suite |
| `profiles/` | gprof hotness | — | profile-guided import (`--profile-dir`) |
| `run_native_lto.py` | — | — | reproducible native LTO baseline (llvm-link + opt + llc) |
| `PERFORMANCE.md` | — | — | devirt/import/LTO performance attribution |

### MiBench (`programs.json`)

| Program | TUs | Workload | Why |
|---|---:|---|---|
| `basicmath_large` | 4 | fixed large arithmetic workload | cross-TU `SolveCubic`/`usqrt`, `libm`, heavy floating output |
| `fft` | 3 | `8 32768` | small cross-TU helpers, `libm`, large floating output |
| `blowfish_bftest` | 7 | test vectors | many cross-TU calls into large crypto functions, old K&R code |
| `bitcount` | 8 | `5000000` iterations | static function-pointer table with targets in six other TUs |

`bitcount` is the flagship cross-TU indirect-call case. The source table in
`bitcnts.c` contains seven targets; six are defined in other TUs. The summary
resolves all seven exactly, and `cir-apply-index` turns the sole indirect call
into a seven-arm guarded chain.

Program-specific source compatibility flags are part of the manifest:

- `basicmath_large`: force-include `stdio.h`/`string.h` (the original source
  uses `printf`/`strcpy` without declarations);
- `fft`: force-include `string.h`/`fourier.h` (`main.c` uses `strncmp` and
  calls `fft_float` without including its header);
- `blowfish_bftest`: `-std=gnu89` (`main` calls `test()` before its
  definition);
- `bitcount`: no extra flags.

The native baseline uses the same flags, so both builds compile the same C.

### Production (`programs-production.json`)

| Program | TUs | Sources | Workload |
|---|---:|---|---|
| `bzip2` 1.0.8 | 8 | bzip2 CLI + libbzip2 | compress a generated 32 MiB input from stdin to stdout |
| `zlib` 1.3.1 `minigzip` | 16 | zlib library + `test/minigzip.c` | gzip a generated 32 MiB input from stdin |
| `lz4` 1.9.4 | 9 | liblz4 + CLI + bench | `lz4 -c -9` on the same generated input |

The harness writes a deterministic 32 MiB text input (`seed=424242`), feeds it
on stdin, and compares the compressed stdout **byte-for-byte**. The zlib build
needs `-DHAVE_UNISTD_H`; lz4 needs `-DXXH_NAMESPACE=LZ4_` and `lib/`/`programs/`
include paths. Lua 5.4.7 is kept as an optional heavy interpreter benchmark.

### Dispatch (`programs-dispatch.json`)

| Program | TUs | Workload | Why |
|---|---:|---|---|
| `dispatch-c` | 5 | 200M events through an exact 8-slot function-pointer table | hot cross-TU indirect call with importable targets |
| `dispatch-cxx` | 4 | 200M virtual `apply` calls over four derived classes | uniform multi-target virtual dispatch |
| `dispatch-cxx-iface` | 3 | 1B virtual calls through an abstract base with one implementation | closed-world promotion + inlining |
| `dispatch-cxx-skew` | 4 | 200M virtual calls, 90/7/2/1 class distribution | profile-guided top-1 promotion |
| `dispatch-cxx-skew-ternary` | 4 | same, with a nested ternary slot selection | Stage 4.7 select-vs-branch parity |

`programs-branchy.json` adds two 1B-iteration C loops: an isolated nested
ternary (`branchy_select`, parity after the 4.7 fix) and a short-circuit
logical condition (`select_friendly`, a CIR select/cmov win).

The C table is defined in `table.c` as
`const dispatch_fn dispatch_table[8] = { ... }`; the handlers live in two
other TUs. `cir-lto-index` resolves the table exactly and emits the target
order, so `cir-apply-index` can choose an index switch instead of a pointer
comparison chain. The C++ benchmarks have out-of-line virtual methods in
separate TUs. `cir-emit-summary` records vtable slot layouts and virtual call
sites; with `--promote-virtual`, the index finds closed-world slot candidates
and the apply pass emits a guarded direct call with the original indirect call
as fallback. Import/inlining can then remove the call. All C++ programs use
`-fno-rtti`, no exceptions and no C++ runtime allocations.

## Usage

From the repository root:

```bash
# Default: devirt-only (single-target), no import
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-production.json \
    --repeats 9 --pin-cpu 0

# Opt-in profit-model import, profile-guided hotness
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-production.json \
    --import --import-mode profit --profile-dir experiments/cir-lto/scale/profiles \
    --hot-inline-threshold 80 --import-max-closure-ops 200 \
    --import-min-calls 1000 --repeats 9 --pin-cpu 0

# Callback/virtual dispatch suite
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-dispatch.json \
    --repeats 9 --pin-cpu 0

# Same suite with import: creates switch + inlined handlers
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-dispatch.json \
    --only dispatch_c --import --hot-inline-threshold 80 \
    --import-max-closure-ops 200 --repeats 9 --pin-cpu 0

# Closed-world virtual promotion, profile selects the hot target
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-dispatch.json \
    --only dispatch_cxx_iface,dispatch_cxx_skew \
    --promote-virtual --max-promotion-targets 1 --import \
    --profile-dir experiments/cir-lto/scale/profiles \
    --hot-inline-threshold 200 --repeats 9 --pin-cpu 0

# Production with hidden visibility to exercise internalization
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-production.json \
    --hidden-visibility --repeats 5 --pin-cpu 0

# ThinLTO headroom: hot cross-TU direct calls
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-pipeline.json \
    --import --repeats 9 --pin-cpu 0

# Extra MiBench programs (6 additional whole-program workloads)
python3 experiments/cir-lto/scale/run_scale.py \
    --programs experiments/cir-lto/scale/programs-mibench-extra.json \
    --repeats 5 --pin-cpu 0

# Native LTO reference for extra MiBench
python3 experiments/cir-lto/scale/run_native_lto.py \
    --programs experiments/cir-lto/scale/programs-mibench-extra.json \
    --repeats 5 --pin-cpu 0

# Native LTO reference for the production suite
python3 experiments/cir-lto/scale/run_native_lto.py \
    --programs experiments/cir-lto/scale/programs-production.json \
    --repeats 9 --pin-cpu 0

# Fast triage
python3 experiments/cir-lto/scale/run_scale.py --only bitcount --repeats 1
```

### ThinLTO-style launch via `clang -fclangir-lto`

The convenient launch path mirrors native ThinLTO (`clang -flto=thin`):

```bash
# Compile each TU to CIR bytecode (like `clang -flto=thin -c`).
build/bin/clang -O2 -fclangir-lto -c a.c -o a.o
build/bin/clang -O2 -fclangir-lto -c b.c -o b.o

# Link through the full CIR cross-module pipeline (like `clang -flto=thin a.o b.o`).
build/bin/clang -O2 -fclangir-lto -fclangir-lto-import a.o b.o -o prog

# Or compile + link from sources in one command.
build/bin/clang -O2 -fclangir-lto -fclangir-lto-import -fvisibility=hidden \
    a.c b.c -lm -o prog
```

`run_scale.py` and `harness/run_experiment.py` use exactly this launch path.
The driver emits CIR bytecode for `-c`, then invokes `cir-lto` in a pre-link
step and performs the final link with the normal linker command, so all clang
compile/include/target/link flags keep working. Pipeline controls are:

- `-fclangir-lto` / `-fclangir-lto=thin` — enable the CIR LTO mode;
- `-fclangir-lto-import` — enable cross-module import/inlining;
- `-fclangir-lto-profile=<file>` — call-count profile;
- `-fclangir-lto-out-dir=<dir>` — keep pipeline artifacts;
- `-fclangir-lto-report=<file>` — write the driver JSON report;
- `-fclangir-lto-jobs=<n>`, `-fclangir-lto-cache-dir=<dir>`,
  `-fclangir-lto-no-cache` — parallelism and cache controls;
- `-Xclangir-lto <arg>` — pass any `cir-lto` option, e.g.
  `--import-mode=all`, `--inline-threshold=40`, `-Xclangir-lto --promote-virtual`.

### Standalone `cir-lto`

`build/bin/cir-lto` is the lower-level driver invoked by
`clang -fclangir-lto`; it can also be called directly on already-emitted CIR
modules (its `--emit-objects-only`, `--object-output`, `--clang-flag`,
`--cleanup` options are used by the clang driver):

```bash
build/bin/cir-lto out/tu0.cir out/tu1.cir --out-dir /tmp/lto -o /tmp/lto/bin \
    --import --jobs 8 --cache-dir /tmp/lto-cache --report /tmp/lto/report.json
```

It emits summaries, builds the index, applies devirtualization, optionally
imports/inlines, internalizes, cleans up, lowers objects and links. Per-module
stages run in parallel; summary/object cache hits are reported.

Useful options: `--build-dir`, `--programs`, `--bench-dir`, `--out`, `--only`,
`--triple`, `--inline-threshold`, `--hot-inline-threshold`,
`--hot-closure-budget`, `--inlining-threshold`, `--import-budget`,
`--import`, `--import-mode {profit,all}`, `--import-max-closure-ops`,
`--import-min-calls`, `--devirt-max-guarded-targets`, `--promote-virtual`,
`--max-promotion-targets`, `--hidden-visibility`, `--profile-dir`, `--skip-import`, `--tool-timeout`,
`--timeout`, `--repeats`, `--pin-cpu`, `--keep`.

The harness default is **devirt-only**: single-target exact calls become
direct calls, while multi-target call sites are left alone. This is
deliberate: the callback benchmark showed that a guarded chain or a switch
without inlining is 13–17% slower than one indirect call. Import is opt-in
with `--import`; when enabled, multi-target devirt is allowed again because
the profit model is expected to clone and inline the hot small targets.

The default profitability gates are `--import-max-closure-ops 200` and
`--import-min-calls 1000` (with a profile); `--import-mode all` keeps the old
static policy for comparison. `--inline-threshold 40` remains the root-size
cutoff and `--inlining-threshold 100` bounds MLIR inlining. `cir-lto-index`
itself defaults to 500 when the flag is omitted. `--pin-cpu` wraps only the
timed runs in `taskset -c <cpu>`; WSL2 still quantizes wall time into ~7%
frequency bins, so treat one-bin differences as noise.

Every program gets `<out>/<program>/result.json`; aggregate files are
`<out>/results.json` and `<out>/report.md`. Workspaces contain per-stage CIR
and statistics, run stdout/stderr, objects, binaries and tool command lines
with stderr tails.

## Pipeline

For each program the harness performs:

1. **Native baseline**: compile every TU with `clang -O2 ... -c`, link with the
   program link flags. Objects are kept for code-size metrics.
2. **CIR build**: compile each TU with `clang -O2 ... -fclangir-lto -c` to a
   CIR bytecode object. The clang driver forwards the same include, language,
   target and codegen flags as the native build (`-fvisibility=hidden`,
   `-fgnuc-version=4.2.1`, PIC/PIE, vectorization, etc. are handled by the
   driver instead of being rediscovered).
3. **Pipeline + link**: one
   `clang -O2 -fclangir-lto <objects> -fclangir-lto-out-dir=... -fclangir-lto-report=... <link flags> -o optimized`
   invocation runs the complete pipeline inside the driver:
   - per-TU summaries (`cir-emit-summary`; exact array-of-function-pointer
     initializers record `function_target_order`);
   - initial index and devirtualization (`cir-apply-index`; exact table-index
     calls become `cir.switch`, single targets become direct calls, other
     multi-target calls are skipped above `max-guarded-targets`);
   - re-summary/re-index after devirtualization so import decisions see the
     post-devirt graph;
   - optional import (`cir-import-index`, then `cir-flatten-cfg`,
     `cir-goto-solver`, bounded `--inline`, `--symbol-dce`), with clone-safety
     and the profit model enforced by the index;
   - post-inline re-index and second `cir-apply-index`;
   - internalization (`cir-internalize-index`) and CIR cleanup;
   - per-module object lowering and the final linker job.
4. **Artifact collection**: the harness reads the driver's
   `-fclangir-lto-out-dir` tree (summaries/index/apply/import/internalize
   stats, final CIR and optimized objects) and converts the initial CIR
   objects to text with `cir-opt` for op-count metrics.
5. **Run and compare**: warm run captures output for checking; timed runs
   discard output and are interleaved (baseline/optimized order reversed on
   alternate repeats). `--pin-cpu` adds a `taskset` prefix to timed runs.

### Stage 4.2 import safety

Before import, the index applies clone-safety facts from `cir-summary`:

- `uses_local_state`: mutable module-local state, including transitive local
  helpers; read-only static tables are safe.
- `uses_tls`, `uses_guarded_static`, `uses_eh`, `uses_varargs`;
- `no_inline`;
- `closure_budget`: the root and its local dependency closure must fit the
  per-module import budget.

Unsafe candidates are reported in `import_rejections` with a reason. Pure
address-taken functions are importable: the clone never escapes and cannot
duplicate state. Aliases resolve to the aliasee body while call sites are
redirected from the alias spelling. Global aliases resolve to the aliasee
table for devirtualization. C++ COMDAT groups are emitted with a
deterministic representative and body fingerprints.

### Stage 4.4a profit model

The benchmark evidence changed the default policy:

- **Devirt-only is the default.** Single-target exact calls are always
  rewritten. Multi-target calls are skipped above
  `--devirt-max-guarded-targets` (default 1 without import, unlimited with
  `--import`), because the callback benchmark showed a guarded chain or
  switch adds a second dispatch branch and is 13–17% slower when the arms are
  not inlined.
- **Import is opt-in.** `--import` enables the import/inline stage. Without
  it the pipeline still re-indexes, internalizes and cleans up.
- **Profit mode** (`--import-mode profit`, default with `--import`) rejects:
  - roots with a local closure above `--import-max-closure-ops` (200);
  - with a profile, roots below `--import-min-calls` (1000);
  - everything the Stage 4.2 clone-safety rules reject.
- **`--import-mode all`** preserves the old static size/hotness policy for
  comparisons.

### Stage 4.4b dispatch benchmarks

The dispatch suite separates two effects that compression workloads confound:

- `dispatch-c` is the positive case: exact 8-slot table, hot targets, small
  closures. The profit model imports all eight handlers; the index switch and
  inlined bodies match native LTO's jump-table shape.
- `dispatch-cxx` is the uniform four-class case: backend parity without
  promotion; a five-arm guarded promotion with inlining loses ~3%.

### Stage 4.6 closed-world virtual promotion

`cir-emit-summary` now records `vtable_slots` for `#cir.vtable` initializers
and marks virtual calls with `virtual_record`, `virtual_slot` and the function
type. `cir-lto-index --promote-virtual` scans all closed-world vtables for
defined methods that can occupy that slot and match the non-`this` signature.
With a profile it keeps the hottest `--max-promotion-targets` candidates.
`cir-apply-index` rewrites the call into a guard on the loaded function
pointer, a direct call with a `this`-pointer bitcast, and the original
indirect call as fallback. `--import` can then clone and inline the selected
target.

Results:

- `dispatch_cxx_iface` (abstract interface, one implementation, 1B calls):
  native 2.373 s, CIR 2.323 s promoted+inlined = **1.022x**, `.text`
  347 B vs 528 B.
- `dispatch_cxx_skew` (90/7/2/1 distribution): profile selects the 90% target;
  promotion+inline is parity with native (0.718 s). The indirect predictor
  already handles the dominant target.
- `dispatch_cxx` (uniform four classes): five-arm guarded promotion is
  1.822 s vs native 1.771 s (0.97x). Multi-target guard chains do not replace
  the C table's jump table.

A separate observation: CIR's nested `?:` lowering produced three dependent
`cmov`s where native Clang emitted branches, a 37% regression on the skewed
selection loop before it was rewritten to `if/else`.

### Stage 4.7 nested-ternary / select parity

Native Clang's scalar conditional codegen emits a profile-counter step: a
dead `zext i1 cond to i64`. CIR did not. Without that instruction, LLVM's
SimplifyCFG speculates the middle ternary arm into a select; with it, the
cost model keeps source-like branches. Simple ternary selects are now marked
`cir.profile_step`, and DirectToLLVM emits the same zext before lowering the
select. Other select users are unaffected.

`dispatch_cxx_skew_ternary`, 200M calls, 7 pinned repeats:

| Build | Runtime (s) | vs native |
|---|---:|---:|
| native-sep | 0.718 | 1.00x |
| CIR before fix | 1.019 | 0.70x |
| CIR after fix | **0.718** | **1.00x** |

The fix removes a ~30% CIR wall-time regression on branchy code and reaches
native parity. Production compression remains within WSL2 timing noise.

### Stage 4.8 branch vs select profitability

Matching native's shape is not universally better. CIR keeps select/cmov
formation for short-circuit logical conditions, where native emits branches:

`select_friendly`, 1B iterations, pinned 9 repeats:

| Variant | Runtime (s) | vs native |
|---|---:|---:|
| native-sep | 3.276 | 1.00x |
| CIR select/cmov | **2.925** | **1.12x** |

The condition is data-dependent; the branchless form avoids mispredictions.
The nested skewed ternary is the opposite case, which is why 4.7 restores
branches there. The remaining refinement is profile-guided shape selection
(branch counts or `__builtin_expect`), not a global preference.

### Stage 4.5 backend parity

The CIR `-cc1` command must receive the driver's language/target flags or
runtime comparisons are meaningless. `discover_target_flags` now takes the
PIC, target CPU, vectorization, `-faddrsig` and `-fgnuc-version=4.2.1` flags
from `clang -###`. The last flag fixed lz4: without `__GNUC__`,
`LZ4_FORCE_INLINE` lost `always_inline`, CIR kept the hot kernels as calls,
and the object was artificially small and slow. The production suite now
matches native LTO's inlining decision and runtime.

### Output comparison modes

- `exact`: normalized stdout must match byte-for-byte;
- `numeric`: non-numeric text must match, floats use absolute/relative
  tolerance (basicmath, FFT);
- `bytes`: raw stdout bytes must match (bzip2, zlib, lz4 compressed streams);
- `clock_time` normalization replaces `Time: ... sec.` values;
- `best_worst` drops nondeterministic `Best`/`Worst` timing lines.

Exit codes must match and equal `expected_exit_code` (0 by default).

## Metrics

The harness reports, per program and in aggregate:

- index: direct/indirect edges, resolved/exact calls, cross-TU targets,
  import candidates/rejections, closure budget, internalize plan;
- apply: direct/guarded/switch rewrites, skipped reasons, target edges;
- import: imported functions/globals, declarations, redirected calls;
- final summaries: functions/globals, ops, calls, linkage;
- textual CIR: bytes, lines, estimated ops, direct/indirect `cir.call`,
  leftover `__cir_import_` markers;
- native vs CIR object `.text` (via `llvm-size`) and file bytes;
- native vs CIR runtime (median of repeats), speedup, `runtime_meaningful`
  (false below 10 ms);
- native build time vs full CIR pipeline time.

CIR op count is a textual pre-LLVM estimate. Cloning/inlining can inflate it
even when the final object shrinks; use object `.text` for code-size
conclusions.

## Current results (2026-12-13)

All production and dispatch numbers use 9 pinned repeats; see
`PERFORMANCE.md` for methodology and the full attribution.

### Production suite, default devirt-only

Command: `--repeats 9 --pin-cpu 0`.

| Program | TUs | Imports | Final indirect | Object `.text` native/CIR | Runtime native/CIR (median, best) |
|---|---:|---:|---:|---:|---:|
| bzip2 | 8 | 0 | 20 | 97.4 / 92.8 KiB | 1.772 / 1.772 s (best 1.772 / 1.722) |
| zlib minigzip | 16 | 0 | 46 | 88.6 / 83.3 KiB | 0.820 / 0.819 s (0.819 / 0.819) |
| lz4 | 9 | 0 | 11 | 212.2 / 198.6 KiB | 0.721 / 0.671 s (0.670 / 0.670) |

Native LTO is neutral on the same workloads (0.9997x, 1.0001x, 1.0003x versus
native separate). CIR best-case is ~3% faster on bzip2, equal on zlib, and
equal on lz4; the lz4 median shift is one WSL2 frequency bin. All compressed
streams are byte-identical to native.

### Production suite, profit import

Command: `--import --profile-dir profiles --hot-inline-threshold 80
--import-max-closure-ops 200 --import-min-calls 1000`.

| Program | Imports | Object `.text` CIR | Runtime CIR |
|---|---:|---:|---:|
| bzip2 | 0 | 92.8 KiB | 1.772 s |
| zlib minigzip | 6 | 101.9 KiB | 0.820 s |
| lz4 | 0 | 198.6 KiB | 0.721 s |

The model imports zlib's hot checksum helpers and their local dependency;
runtime is unchanged and `.text` grows 22%. It rejects lz4's large closures
and bzip2's local-state candidates. This is better than the old full-import
policy but still shows that size/call-count gates are not a full cost model.

### Production, hidden visibility + internalization

Command: `--hidden-visibility --repeats 5 --pin-cpu 0`.

| Program | Internalized f/g | `.text` CIR | Runtime |
|---|---:|---:|---:|
| bzip2 | 17 / 24 | 91.5 KiB | 1.000x |
| zlib minigzip | 68 / 2 | 65.1 KiB | 1.000x |
| lz4 | 34 / 4 | 193.8 KiB | 1.000x |

All three pass with byte-identical output. Internalization removes linker-visible
symbols that are no longer referenced across modules; `main` is excluded from
the internalize plan.

### ThinLTO headroom: cross-TU call pipeline

`call_pipeline` is the workload class where import is supposed to matter:
four tiny stages in separate TUs called in a 1B-iteration loop. Native
separate compilation cannot inline them; native LTO can; CIR imports all four
and inlines them.

| Variant | Runtime (s) | vs native-sep |
|---|---:|---:|
| native-sep | 4.780 | 1.00x |
| native-LTO (PIC) | 1.972 | 2.45x |
| CIR import + inline | **1.922** | **2.49x** |

CIR matches native LTO here (parity at best-case; ~1.03x by median) and the
object text is 709 B versus 644 B for native separate objects (native LTO
combined object: 817 B); the new clang-driver lowering emits the same standard
unwind tables as native, so the comparison is like-for-like. This is the
concrete answer to "where is the ThinLTO runtime gain":
in hot cross-module calls, not in compression.

The effect is not an artifact of trivial arithmetic stages.
`call_pipeline_medium` keeps the same six-TU shape but gives each stage a real
hash-mixing body (about 115 CIR ops in the import closure). Native LTO still
wins 1.42x over separate compilation, and CIR import captures all of it:

| Variant | Runtime (s) | vs native-sep |
|---|---:|---:|
| native-sep | 2.912 | 1.00x |
| native-LTO (PIC) | 2.047 | 1.42x |
| CIR devirt-only | 2.826 | 1.03x |
| CIR import + inline | **2.051** | **1.42x** |

The four variants were timed interleaved on one pinned CPU, nine rounds each.
CIR import is within 0.15% of native LTO, and the inner loop disassembles
instruction-for-instruction identically. Separate harness runs land at
1.31–1.32x for both CIR import and native LTO because WSL2 moves absolute
runtimes between frequency bins; the within-run comparison is the stable
one. This shows import is not limited to inlining a chain of one-line
functions: it also enables LTO's optimization of a real cross-TU dataflow.

### Dispatch suite

| Program | Variant | Runtime (s) | vs native-sep | Mechanism |
|---|---|---:|---:|---|
| dispatch-c | native-sep | 1.722 (best 1.620) | 1.00x | one indirect call/event |
| dispatch-c | CIR default | 1.722 (best 1.671) | 1.00x | 8-target call skipped (`target_limit`) |
| dispatch-c | CIR profit import | 1.620 (best 1.570) | 1.03x best | switch + 8 inlined handlers |
| dispatch-c | native-LTO | 1.610 | 1.00–1.03x | jump table + inlined bodies |
| dispatch-cxx | native-sep | 1.771 | 1.00x | uniform virtual call |
| dispatch-cxx | CIR default | 1.771 | 1.00x | unresolved vtable call |
| dispatch-cxx | CIR promote top-5 + inline | 1.822 | 0.97x | five-arm guard chain |
| dispatch-cxx-iface | native-sep | 2.373 | 1.00x | single implementation |
| dispatch-cxx-iface | CIR promote + inline | **2.323** | **1.022x** | one guard + inlined body |
| dispatch-cxx-skew | native-sep | 0.719 | 1.00x | 90/7/2/1 distribution |
| dispatch-cxx-skew | CIR promote hot + inline | 0.718 | 1.00x | top-1 profile guard |
| dispatch-cxx-skew-ternary | native-sep | 0.718 | 1.00x | nested ternary branches |
| dispatch-cxx-skew-ternary | CIR before 4.7 | 1.019 | 0.70x | dependent select/cmov chain |
| dispatch-cxx-skew-ternary | CIR after 4.7 | **0.718** | **1.00x** | source-like branches |
| branchy_select | native/CIR | 2.874 / 2.874 | 1.00x | C branchy parity |
| select_friendly | native-sep | 3.276 | 1.00x | short-circuit logical branches |
| select_friendly | CIR default | **2.925** | **1.12x** | select/cmov avoids mispredicts |

The forced no-inline C variants are the cautionary result: guarded chain
2.021 s (0.83x), index switch 1.921 s (0.87x). Multi-target devirtualization
without inlining is not profitable. For C++, a single-implementation
interface at 1B calls is the one small reproducible win (~2%); uniform
multi-target promotion loses ~3%, and the skewed case is parity because the
indirect predictor already follows the dominant target.

### MiBench bitcount

The 7-target static table remains a small, workload-dependent guarded-chain
win (about 3% over CIR no-devirt in earlier sessions). It is no longer the
headline: the dispatch suite shows the opposite sign when the arms are not
inlined, which is why the default now limits multi-target devirt.

## Findings

1. **`cir_private` was misclassified as strong linkage.** CIR string literals
   are private globals named `.str` in every TU. The index treated them as
   external strong definitions and aborted with
   `multiple strong definitions of '.str'`. Index and apply now treat
   `cir_private` as local; a regression test covers duplicate private names.
2. **Nested early returns need flattening.** The generic MLIR inliner only
   rewrites top-level terminators. Both harnesses run `--cir-flatten-cfg`
   before inline.
3. **Real C `goto` needs the goto solver.** bzip2's `goto`/label functions
   failed after flatten+inline with `goto/label mismatch`. Running
   `--cir-flatten-cfg --cir-goto-solver` before `--inline` fixes it.
4. **Uninitialized union members crash the summary.** `initializerTargetsExact`
   called `isa<cir::ZeroAttr>` on a null attribute for union members not
   present in a `ConstRecordAttr`; Lua's `expdesc` union triggered a segfault.
   Null-checking the attribute fixes it.
5. **Anonymous/layout-less records caused false ABI mismatches.** `anon.N`
   records are module-local, and a complete record without a layout is not an
   ABI fact. The index ignores both; records with layouts are still compared.
6. **Address-taken pure functions became importable.** The clone never
   escapes; state facts prove that duplication is safe. bitcount imports six
   pure table targets at threshold 300.
7. **Clone safety matters.** Functions with mutable local state, TLS, guarded
   static initialization, EH or varargs are rejected. Without this, imports
   could duplicate state or hit unsupported lowering (Lua's `va_start`).
8. **Closure budget and bounded inliner control bloat.** Charging only the
   root's ops underestimated local closures. Closure-aware budgets plus
   `--inlining-threshold=100` keep production object sizes near native; the
   unlimited MLIR inliner previously exploded lz4 to 4.3M CIR ops / 6.7x text.
9. **Forced-inline semantics were lost in CIR compilation.** The harness's
   `-cc1` command bypassed the driver's `-fgnuc-version=4.2.1`, so lz4's
   `#ifdef __GNUC__` force-inline macros expanded without `always_inline`.
   CIR kept `LZ4HC_Insert` as a call; the object looked 2x smaller and ran
   ~10% slower. Forwarding the driver's language/target flags fixed lz4 and
   made CIR's inlining decision match native.
10. **Table-order devirtualization beats a comparison chain.** The summary now
    records exact array slots in order, and apply can emit `cir.switch` on the
    array index. LLVM lowers it to the same jump table native LTO builds.
    Without inlining, however, the extra dispatch branch still loses.
11. **Single-target devirt is unconditionally safe; multi-target is not.**
    The callback benchmark is the first mechanism-level CIR win: switch +
    inlined handlers removes a 16% without-inlining regression and reaches
    native LTO, about 3% below native separate at best. It only works when
    the profit import model clones all hot small targets. A guarded chain or
    a jump table alone is a 13–17% regression.
12. **Import profitability is more than a size cutoff.** On zlib the profit
    model still spends 22% `.text` for six hot leaf imports with no runtime
    change. The next step is a benefit estimate (call-overhead removal versus
    code growth and optimization enablement), not only closure/call-count
    gates.
13. **C++ virtual calls needed a separate resolver.** The summary now records
    vtable slot layouts and virtual call sites. Closed-world promotion plus
    inlining gives ~2% on a single-implementation interface (1B calls); the
    monomorphic indirect call was already well predicted, so the win is small.
14. **Virtual-promotion profitability depends on target count.** A uniform
    four-class hierarchy with a five-arm guard chain is 0.97x; the skewed
    (90/7/2/1) profile top-1 case is parity. The C table's jump table remains
    the right mechanism for dense dispatch.
15. **Conditional lowering can dominate the measurement.** CIR emitted three
    dependent `cmov`s for a nested `?:` where native used branches, a 37%
    regression on the skewed loop. The benchmark now uses `if/else`; the
    select-vs-branch gap is tracked separately.
16. **The select/branch gap was a missing profile-step zext.** Native Clang
    emits a dead `zext i1 cond to i64` for scalar ternaries; without it,
    SimplifyCFG speculated the middle arm into a select. Marking simple
    ternary selects with `cir.profile_step` and emitting the zext in
    DirectToLLVM restores the native branch shape: the ternary skew benchmark
    goes from 1.019 s to 0.718 s, reaching native parity.
17. **Select is not always worse than branch.** On `select_friendly`,
    CIR's select/cmov lowering is 1.12x faster than native branches
    (2.925 vs 3.276 s) because the condition is data-dependent. The two
    benchmarks bracket the tradeoff: skewed nested ternary wants branches,
    unpredictable short-circuit logic wants selects. A single global shape
    preference is wrong; profile-guided selection is the next step.
18. **Workload selection decides whether ThinLTO has any gain.** The
    `call_pipeline` workload (four tiny cross-TU stages) is 2.49x faster than
    native separate and matches native LTO after import+inline.
    `call_pipeline_medium` (four hash stages with real bodies) confirms it at
    1.42x, again matching native LTO. Compression workloads have ~zero
    native-LTO headroom and therefore show parity. Future benchmark selection
    should start from measured native-LTO headroom, not from program size or
    popularity.

## Limitations

- Compression production programs have no hot cross-TU call opportunities;
  the dispatch suite, `bitcount`, and the two pipeline programs cover those
  shapes. The pipeline programs are synthetic by design, but they isolate the
  import/inline mechanism cleanly; `call_pipeline_medium` adds non-trivial
  stage bodies so the result is not only constant folding across one-line
  calls.
- WSL2 quantizes runtimes into ~7% frequency bins even when pinned. The
  32 MiB production workloads are 0.7–1.8 s, so a one-bin median shift is
  expected; best-case and interleaved ratios are reported alongside medians.
- The profit model is still mostly a cost gate. It rejects large closures,
  cold roots and unsafe clones, but cannot estimate whether inlining a hot
  leaf (for example zlib `adler32`/`crc32`) removes enough call overhead to
  pay for the code growth.
- C++ virtual promotion is opt-in and conservative. Candidate discovery uses
  vtable slot signatures without a full class hierarchy, relies on closed
  linkage, and is most useful with a profile selecting a small number of hot
  targets. Uniform multi-target hierarchies still lose to the indirect call.
- Branch/select shape is still chosen without profile information. The
  nested-`?:` fix and the `select_friendly` win show the answer is
  workload-dependent; a profile-guided or `__builtin_expect`-driven choice is
  still missing.
- Internalization is exercised with `--hidden-visibility`. Production builds
  now internalize 17/68/34 functions and 24/2/4 globals (bzip2/zlib/lz4) with
  byte-identical output, smaller `.text`, and parity runtime. The index keeps
  `main` externally visible; other linker-visible entry points would need the
  same treatment.
- Lua stress remains outside the pass/fail production gate. It passes with
  identical output, but static import/inlining costs 4.3x code size and
  0.68x runtime. Profile-guided import does not rescue it: gprof sees
  `luaV_execute` as one call because the hot work is inside the interpreter
  loop, so call-count selection picks setup-time helpers. Importing just the
  hottest root still costs 3.33x `.text` for 0.96x runtime (see
  `PERFORMANCE.md`). Varargs are rejected rather than fully supported.
- `--cir-flatten-cfg`/`--cir-goto-solver` change CIR structure before
  inlining. They are correctness enablers, not a full CIR optimization
  pipeline.
- Struct-heavy C code exposes summary size: the Lua initial summaries are
  ~83 MiB because each function stores its full type spelling. A compact
  type-image/type-ID schema is a follow-up.
- The Python scale harness remains sequential for baseline compilation and
  timing; the `cir-lto` stages invoked by `clang -fclangir-lto` run per-module
  stages in parallel with a content-addressed summary/object cache, but
  importing is still per-index rather than lazy per-function.
- `clang -fclangir-lto` compiles C/C++ sources and forwards clang's normal
  compile/include/target/link flags; the pre-link `cir-lto` hook is currently
  wired into the GNU/ELF linker toolchain (the platform used by all scale
  benchmarks). Intermediate CIR/summary artifacts are sidecars in the driver
  out-dir, not sections of the object file.

## Next experiments

1. Gate new benchmarks on measured native-LTO headroom; only workloads with
   a real 2%+ LTO gap are useful for import/ThinLTO experiments.
2. Add profile-guided branch/select shape selection using branch counts or
   `__builtin_expect`.
3. Replace the size/call-count profit gates with a benefit estimate that
   compares removed call overhead against code growth.
4. Resolve local/struct dispatch tables and casts to widen callback coverage.
5. Lazy per-function materialization from CIR/bitcode (driver/cache/parallel
   are already in place).
6. Re-run the headline numbers on bare-metal Linux to remove WSL2 timing
   quantization.
