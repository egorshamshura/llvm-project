# Performance attribution (Stages 4.3–4.5)

Goal: explain where runtime gains can come from in the CIR cross-module
pipeline, instead of only checking correctness. Every variant produces
byte-identical output; only code generation and optimization differ.

## Methodology

- Production benchmarks: bzip2, zlib minigzip, lz4. Input: deterministic
  32 MiB text (`seed=424242`) on stdin.
- Callback benchmarks: C function-pointer table and C++ virtual dispatch.
  Both run 200M deterministic events and print a checksum.
- The CIR build uses the ThinLTO-style clang driver launch:
  `clang -O2 ... -fclangir-lto -c` per TU and one
  `clang ... -fclangir-lto ...` link that runs the whole pipeline. The clang
  driver forwards include, language, target, codegen and link flags
  (`-fgnuc-version=4.2.1`, PIC, target CPU/features, vectorization,
  `-faddrsig`, unwind tables), so both builds see the same source and target
  ABI. Earlier measurements used a manual `clang -cc1 -emit-cir` harness;
  runtime conclusions are unchanged, while object text is now like-for-like
  (includes `.eh_frame` on both sides).
- Timed binaries can be pinned with `--pin-cpu 0` to reduce WSL2 migration
  noise. WSL2 still quantizes runtimes into ~7% frequency bins, so medians can
  move by one bin between sessions. Both median and best-case (minimum) are
  reported; differences below one bin are not treated as real.
- Variants:
  - `native-sep`: `clang -O2` per TU, separate compilation.
  - `native-LTO`: per-TU bitcode → `llvm-link` → `opt -O2` →
    `llc -relocation-model=pic` → PIE link. Reproduce with
    `run_native_lto.py`.
  - `CIR devirt`: the default pipeline. Single-target devirtualization,
    cleanup and per-TU LLVM `-O2`; multi-target devirtualization is skipped
    unless import is enabled.
  - `CIR profit`: opt-in import (`--import`) with the profit model in
    `cir-lto-index`: profile call count ≥ `--import-min-calls` and local
    closure ≤ `--import-max-closure-ops`, plus the existing clone-safety gates.
  - `CIR all-import`: the old size-only policy (`--import --import-mode all`),
    kept for comparison.

## Production runtime (32 MiB, 9 pinned repeats)

Within one harness run, native-sep and CIR are interleaved. Values are
medians in seconds; the best case is in parentheses.

| Program | native-sep | CIR devirt | CIR profit | native-LTO |
|---|---:|---:|---:|---:|
| bzip2 | 1.772 | **1.772** (1.722) | 1.772 (no imports) | 1.822* |
| zlib minigzip | 0.820 | **0.819** | 0.820 (6 imports) | 0.869* |
| lz4 | 0.721 | **0.671** (0.670) | 0.721 (no imports) | 0.770* |

`*` The native-LTO column comes from a separate pinned session whose CPU
frequency bin was one step slower; its *ratio* to native-sep measured in the
same session is what matters: 0.9997x, 1.0001x, 1.0003x. Native LTO is neutral
on these compression workloads. Comparing best-case times across sessions,
bzip2 CIR is ~3% faster than native, zlib is equal, and lz4 is equal. The lz4
median difference is one 7% WSL2 frequency bin, not a proven win.

Production `.text`, per-TU object sum (KiB):

| Program | native-sep | CIR devirt | CIR profit | native-LTO object |
|---|---:|---:|---:|---:|
| bzip2 | 97.4 | **92.8** | 92.8 | 94.2 |
| zlib | 88.6 | **83.3** | 101.9 | 93.1 |
| lz4 | 212.2 | **198.6** | 198.6 | 217.9 |

The profit model imports only six zlib functions (`adler32`, `crc32`,
`_tr_flush_bits`, its local `bi_flush` dependency). Runtime is unchanged while
zlib `.text` grows 22%; the old full-import policy grew it further and was
slower. The model correctly rejects lz4's large or stateful hot closures and
bzip2's local-state candidates.

With `--hidden-visibility`, internalization becomes active: bzip2 internalizes
17 functions/24 globals, zlib 68/2, lz4 34/4, and `.text` drops to
91.5/65.1/193.8 KiB with byte-identical output and parity runtime. The index
excludes `main` from the internalize plan so the final link still finds the
entry point.

## Direct cross-TU call pipeline

This is the workload class where ThinLTO-style import is supposed to matter:
four tiny stages, each in its own TU, called in a 1B-iteration loop.

`call_pipeline`, 1B iterations, pinned 9 repeats:

| Variant | Runtime (s) | vs native-sep |
|---|---:|---:|
| native-sep | 4.780 | 1.00x |
| native-LTO (PIC) | 1.972 | 2.45x |
| CIR import + inline | **1.922** | **2.49x** |

Native separate compilation cannot inline the four external calls. Native LTO
inlines them and wins 2.45x; the CIR pipeline imports all four, inlines them,
and reaches 2.49x — about 1.03x over native LTO by median and parity at
best-case. Imported `.text` is 709 B versus 644 B for native separate objects
(native LTO combined object: 817 B); the clang-driver lowering now emits the
same standard unwind tables as native, so the comparison is like-for-like.

This closes the "no runtime gain" question: the gain is real when the workload
contains hot cross-module calls. Compression programs do not; the pipeline
suite does.

The result is not specific to one-line stages. `call_pipeline_medium` replaces
each stage with a real hash-mixing body (~115 CIR ops in the closure). Native
LTO retains a 1.42x win over separate compilation, and CIR import captures it:

| Variant | Runtime (s) | vs native-sep |
|---|---:|---:|
| native-sep | 2.912 | 1.00x |
| native-LTO (PIC) | 2.047 | 1.42x |
| CIR devirt-only | 2.826 | 1.03x |
| CIR import + inline | **2.051** | **1.42x** |

Interleaved, pinned, nine rounds. CIR import is 0.15% behind native LTO; the
hot loop disassembles identically. Separate harness runs report 1.31x for CIR
import and 1.32x for native LTO — WSL2 frequency-bin shifts change absolute
runtimes between runs, so only within-run comparisons are stable. So import
also recovers LTO's cross-TU optimization on non-trivial bodies, not just on
trivial call chains.

## Stage 4.5: backend/codegen parity

The largest CIR gap was not in the cross-module pipeline. The scale harness
compiles CIR with `clang -cc1`, bypassing driver language options. The driver
passes `-fgnuc-version=4.2.1`; the harness did not. lz4's `LZ4_FORCE_INLINE`
is:

```c
#ifdef __GNUC__
#  define LZ4_FORCE_INLINE static inline __attribute__((always_inline))
#else
#  define LZ4_FORCE_INLINE static inline
#endif
```

Without `__GNUC__`, CIR emitted `inline_hint` instead of `always_inline`, so
`LZ4HC_Insert` and the other force-inlined kernels remained calls while the
native build inlined them. This alone explained the ~10% lz4 gap and the
suspiciously small CIR object (105 KiB vs 217 KiB native). The harness now
discovers and forwards `-fgnuc-version=4.2.1` together with the target CPU,
PIC and vectorization flags.

After the fix:

- CIR lz4 `.text` grows to ~199 KiB (native 212 KiB), matching the native
  inlining decision, and runtime reaches parity (best case 0.670 s vs 0.670 s
  native; the old CIR build was 0.800 s with the same input).
- CIR is not slower on zlib and is slightly faster on bzip2 best-case.
- CIR native-LTO headroom on compression is essentially zero.

## Stage 4.4b: callback and virtual dispatch

`programs-dispatch.json` adds two deterministic, multi-TU dispatch workloads.
`dispatch-c` has an exact 8-slot function-pointer table: four handlers in
`handlers_a.c`, four in `handlers_b.c`, the table in `table.c`, and the hot
loop in `engine.c`. `dispatch-cxx` has four derived classes overriding a
virtual method in two TUs, with the hot virtual call in `engine.cpp`.

C dispatch, 200M events, pinned results:

| Variant | Runtime (s) | vs native-sep | Notes |
|---|---:|---:|---|
| native-sep | 1.722 (best 1.620) | 1.00x | one indirect call per event |
| CIR devirt-only, default | 1.722 (best 1.671) | 1.00x | 8-target call left indirect (`target_limit`) |
| CIR devirt-only, forced chain | 2.021 | 0.83x | guarded chain without inlining |
| CIR devirt-only, forced switch | 1.921 | 0.87x | jump table without inlining |
| CIR profit import | 1.620 (best 1.570) | **1.03x best** | switch + all 8 targets inlined |
| native-LTO (PIC) | 1.61 | 1.00–1.03x | jump table + inlined bodies |

The native-sep and profit rows come from different frequency bins, so compare
the best cases: 1.570 s CIR versus 1.620 s native-sep, about 3%. CIR matches
the PIC native-LTO jump-table build (~1.61 s) at the same optimization level.
The unambiguous gain is within the CIR pipeline: switch without inlining is
1.921 s, and adding the profit import/inline stage removes 16%.

This is the central Stage 4.4a result: **multi-target devirtualization is a
pessimization unless the targets are also inlined.** The guarded chain and
even the jump-table switch add a second indirect branch or a compare chain
where the original code had one predicted indirect call. With the profit
import model, all eight hot, small-closure handlers are cloned and inlined;
the switch then lowers to the same dense jump table native LTO builds, and
CIR matches native LTO (best case about 3% below native separate).

The default policy now devirtualizes only single-target call sites. This
avoids the 17% regression on the callback benchmark while keeping the
unambiguous direct-call optimization. Import is opt-in (`--import`), and the
index profit model decides which calls are worth cloning.

C++ virtual dispatch, 200M events, pinned medians:

| Variant | Runtime (s) | vs native-sep | Resolution |
|---|---:|---:|---|
| native-sep | 1.771 | 1.00x | — |
| CIR devirt-only | 1.771 | 1.00x | unresolved |
| CIR promote top-5 + inline | 1.822 | 0.97x | all five methods |

The uniform four-class case is still a loss: a five-arm guarded chain adds
more dispatch than the predicted indirect call. The profile-guided top-1 case
(`dispatch_cxx_skew`, 90/7/2/1) is parity; the indirect predictor already
handles the dominant target.

### Stage 4.6: closed-world virtual promotion

The summary now records exact vtable slot layouts (`vtable_slots`) and marks
virtual call sites with `virtual_record`/`virtual_slot`. `cir-lto-index
--promote-virtual` finds defined methods that can occupy that slot across all
closed-world vtables, selects at most `--max-promotion-targets` (profile hot
targets first), and `cir-apply-index` emits a guarded direct call with a
`this` pointer bitcast and the original indirect call as fallback. Import can
then clone and inline the selected target.

The win appears when the interface has a single implementation and the
workload is long enough to cross the WSL2 noise floor:

`dispatch_cxx_iface`, 1B virtual calls, pinned 9 repeats:

| Variant | Runtime (s) | vs native | CIR `.text` |
|---|---:|---:|---:|
| native-sep | 2.373 | 1.00x | 528 B |
| CIR devirt-only | 2.373 | 1.00x | 296 B |
| CIR promote + inline | **2.323** | **1.022x** | 347 B |

Removing the indirect call and inlining the single implementation wins about
2%. A monomorphic indirect call is already well predicted, so the gain is
small but reproducible. The multi-target case remains the opposite sign; the
branchy guarded chain is not a substitute for the C table's jump table.
A side observation from this stage became Stage 4.7: lowering a nested `?:`
through CIR `select` produced three dependent `cmov`s where native Clang
emitted branches.

### Stage 4.7: nested ternary / select parity

Clang's scalar conditional codegen computes a profile-counter step, a dead
`zext i1 cond to i64`. CIR omitted it. Without that extra instruction, LLVM's
SimplifyCFG speculates the middle ternary arm into a select; with it, the cost
model keeps the source-like branches. The fix marks simple ternary selects
with `cir.profile_step` and DirectToLLVM emits the same zext before the
select. Non-ternary selects are unchanged.

`dispatch_cxx_skew_ternary` (nested ternary + virtual dispatch, 200M calls,
7 pinned repeats), controlled before/after:

| Build | Runtime (s) | vs native |
|---|---:|---:|
| native-sep | 0.718 | 1.00x |
| CIR before fix | 1.019 | 0.70x |
| CIR after fix | **0.718** | **1.00x** |

The old CIR build was 42% slower than native on this loop; the fix removes a
~30% wall-time regression and reaches parity. Production compression remains
within WSL2 timing noise, and the full CIR lit suite is green. The same
pattern is covered by `branchy-select`, which stays at parity on a C branchy
loop.

### Stage 4.8: branch vs select profitability

Matching native's branch shape is not always the best target. On a hot
short-circuit condition that native lowers as branches, CIR keeps select/cmov
formation and wins:

`select_friendly`, 1B iterations, pinned 9 repeats:

| Variant | Runtime (s) | vs native |
|---|---:|---:|
| native-sep | 3.276 | 1.00x |
| CIR select/cmov | **2.925** | **1.12x** |

The condition is data-dependent and not perfectly predictable; CIR's
branchless form avoids mispredictions. The nested-ternary case is the
opposite: with skewed data, native's branches win and CIR's old select chain
lost 42%. The default now keeps both shapes where they are profitable;
profile-guided shape selection is the remaining refinement.

`branchy-select` adds both probes to the scale suite: a skewed nested ternary
(parity after 4.7) and a short-circuit logical selection (1.12x CIR win).

## MiBench bitcount

The earlier 7-target static table benchmark still shows a small guarded-chain
win in some sessions (about 3% over CIR no-devirt). That workload has a
different branch pattern and was measured before the target-limit policy. The
C dispatch benchmark is the stronger, more production-shaped signal: without
inlining, multi-target devirt loses. The default now favors the safe case.

## Lua: why profile-guided import does not fix an interpreter

Lua 5.4.7 (33 TUs) has ~9% native-LTO headroom, so it looked like a candidate
for the profit model. It is not: the hot workload is a table/arithmetic loop
whose work happens inside one long-running `luaV_execute` invocation. A gprof
profile records `luaV_execute` as **one call** and attributes 100% of samples
to it; helpers such as `luaH_finishset` show 100k calls only because they run
during table construction, not in the 100M-iteration measurement loop.

| Variant | Imports | `.text` | Runtime (s) | vs native-sep |
|---|---:|---:|---:|---:|
| native-sep | — | 233.6 KiB | 1.123 | 1.00x |
| CIR devirt-only | 0 | 203.3 KiB | 1.173 | 0.96x |
| CIR profile import, min-calls 1000, hot threshold 300 | 18 | 3.34x native | 1.325 | 0.89x |
| CIR profile import, hottest root only | 14 | 3.33x native | 1.173 | 0.96x |

Call-count hotness selects the wrong roots for an interpreter: the profiled
hot calls are setup-time helpers, and importing `luaH_finishset` drags in its
whole `luaH_newkey`/resize closure (14 functions) without changing the hot
loop. Full static import was even worse (222 imports, 4.3x `.text`, 0.68x
runtime). Lua stays outside the pass/fail production gate.

This experiment also exposed a real import bug: clones were marked internal
but kept the source function's hidden visibility, so LLVM aborted in
`convertFunctionSignatures` (`local linkage requires default visibility`).
`cir-import-index` now resets `global_visibility` to default, with regression
coverage in `clang/test/CIR/Transforms/import-visibility.test`.

## Expanded benchmarks: what actually beats LLVM IR?

To widen the evidence beyond the synthetic pipeline and compression benchmarks,
six additional MiBench programs were added (`programs-mibench-extra.json`):
`adpcm` (2 TU, 26 MiB PCM encode), `patricia` (2 TU, routing trie),
`qsort` (1 TU, 60k vectors), `dijkstra` (1 TU), `gsm` (23 TU, audio encoding)
and `jpeg_cjpeg` (32 TU, progressive JPEG encode, 333 indirect calls). The
four original MiBench programs were re-measured as well. Each program was run
through native separate compilation, the reproducible native LTO baseline,
CIR devirt-only and CIR import; runtime values below are interleaved, pinned
medians (7 rounds for the new suite; small programs are sub-100 ms, so ~1%
differences are timing noise).

| Program | TUs | native sep | native LTO | CIR devirt | CIR import | imports | CIR `.text` (sep -> import) |
|---|---:|---:|---:|---:|---:|---:|---:|
| adpcm | 2 | 0.1059 | 0.1041 (1.017x) | 0.1058 (1.001x) | 0.1051 (1.008x) | 0 | 1586 -> 1586 B |
| patricia | 2 | 0.0495 | 0.0489 (1.013x) | 0.0493 (1.004x) | 0.0497 (0.996x) | 0 | 1832 -> 1832 B |
| qsort | 1 | 0.0291 | 0.0294 (0.993x) | 0.0293 (0.995x) | 0.0292 (0.999x) | 0 | 795 -> 795 B |
| dijkstra | 1 | 0.0193 | 0.0193 (1.001x) | 0.0193 (1.002x) | 0.0192 (1.005x) | 0 | 1778 -> 1778 B |
| gsm | 23 | 0.0760 | 0.0752 (1.011x) | 0.0758 (1.002x) | 0.0756 (1.004x) | 2 | 60232 -> 60425 B |
| jpeg_cjpeg | 32 | 0.0100 | 0.0102 (0.977x) | 0.0101 (0.989x) | 0.0099 (1.009x) | 36 | 96371 -> 119803 B |

`call_pipeline`, `call_pipeline_medium`, `dispatch_c`, `dispatch_cxx_iface`,
`select_friendly` and the production programs are summarized together with
the fresh MiBench/devirt measurements:

| Program | TUs | native sep | native LTO | CIR variant | CIR time | CIR vs sep | CIR vs LTO |
|---|---:|---:|---:|---|---:|---:|---:|
| call_pipeline | 6 | 4.780 | 1.972 | import+inline | 1.922 | 2.49x | ~1.03x |
| call_pipeline_medium | 6 | 2.912 | 2.047 | import+inline | 2.051 | 1.42x | 0.998x |
| dispatch_c | 5 | 1.619 | 1.619 | import + switch | 1.619 | 1.00x | 1.00x |
| dispatch_cxx_iface | 3 | 2.337 | 1.846 | promote-virtual + import | 2.293 | 1.02x | 0.805x |
| select_friendly | 2 | 3.273 | 3.223 | default | 2.872 | 1.14x | 1.12x |
| branchy_select | 2 | 2.873 | 2.822 | default | 2.873 | 1.00x | 0.982x |
| bzip2 | 8 | 1.721 | 1.771 | devirt-only | 1.721 | 1.00x | ~1.03x |
| zlib_minigzip | 16 | 0.819 | 0.819 | devirt-only | 0.819 | 1.00x | 1.00x |
| lz4 | 9 | 0.670 | 0.670 | devirt-only | 0.670 | 1.00x | 1.00x |
| basicmath_large | 4 | 0.1681 | 0.1672 | devirt-only | 0.1681 | 1.00x | 1.00x |
| fft | 3 | 0.0352 | 0.0338 | devirt-only | 0.0353 | 0.999x | 1.00x |
| bitcount | 8 | 0.2179 | 0.2165 | devirt-only | 0.2178 | 1.00x | 1.00x |
| lua | 33 | 1.118 | 1.118 | devirt-only | 1.174 | 0.957x | 0.95x |

On `jpeg_cjpeg`, CIR import selected 36 functions, doubled final indirect
calls from 333 to 662 (imported clones duplicated callback bodies) and grew
`.text` from 96 KiB to 120 KiB with no runtime gain. `gsm` imports two small
functions and is neutral. These are negative results for static import on
data-processing code without native-LTO headroom, and they reinforce the need
for a real benefit/cost model.

### Which optimizations give a gain over LLVM IR?

1. **Branchless conditional lowering is the only measured CIR-specific
   runtime win over LLVM IR/LTO.** `select_friendly` (unpredictable
   short-circuit condition) is 1.14x faster than native Clang's LLVM IR and
   1.12x faster than native LLVM LTO (2.872 s vs 3.273 / 3.223 s). The gain
   comes from keeping the condition as `select`/`cmov` instead of branches that
   mispredict. It is a CIR lowering/control-flow shape choice, not a
   cross-module ThinLTO optimization. Conversely, `branchy_select` (skewed
   ternary) is 1.00x parity after `cir.profile_step`; the shape must depend on
   the condition's predictability.
2. **Cross-module direct-call import/inlining gives a large gain relative to
   native separate LLVM IR, but only matches LLVM LTO.** `call_pipeline` is
   2.49x and `call_pipeline_medium` 1.42x faster than native separate
   compilation; native LLVM LTO is 2.43x / 1.42x, and CIR import is within
   timing noise of LTO (0.998–1.03x). So this is a real gain over separate
   LLVM IR, but not an advantage over LLVM's own ThinLTO.
3. **Exact function-pointer devirtualization + switch + inlining reaches
   LLVM LTO parity, not a win over it.** `dispatch_c` removes the indirect
   call and inlines eight handlers, but fresh 5-repeat measurements are 1.00x
   against both native separate and native LTO; earlier best-case readings of
   ~1.03x were within WSL2 noise. Without inlining, multi-target dispatch is a
   pessimization (0.83–0.87x, documented above).
4. **Closed-world C++ virtual promotion is a small win over native separate
   compilation but loses to LLVM LTO.** `dispatch_cxx_iface` is 1.02x faster
   than native separate compilation, but LLVM LTO inlines `run_iface` across
   TUs and is 1.27x faster (1.846 s vs CIR 2.293 s, CIR 0.805x of LTO). The
   CIR promoted loop still checks the vtable every iteration and remains in
   `run_iface` instead of being inlined into `main`. This is a clear gap to fix
   in CIR's import/inlining policy before claiming a C++ advantage.
5. **Ternary lowering (`cir.profile_step`) removes a regression, not a gain.**
   It took `dispatch_cxx_skew_ternary` from 1.019 s (0.70x native) to 0.718 s
   parity by preserving branches for skewed conditions.
6. **Internalization/cleanup helps code size, not runtime.** Hidden-visibility
   production builds internalize 17/68/34 functions and reduce `.text`
   (bzip2/zlib/lz4 91.5/65.1/193.8 KiB in the hidden run; fresh default builds
   are 98.0/91.0/213.6 KiB vs native 99.7/90.7/217.3 KiB) with byte-identical
   output and 1.00x runtime.

**Bottom line:** across these 20+ programs, CIR cross-module optimizations are
an alternative implementation of ThinLTO-class wins: they recover separate-
compilation losses on hot small cross-TU calls, but do not beat native LLVM
LTO. The one measured place where ClangIR itself produces faster code than
LLVM IR from Clang is conditional lowering (select/cmov vs mispredicted
branches), plus code-size wins from internalization. The next CIR-specific
opportunities are a real import cost model (avoid JPEG/Lua-style bloat) and
inlining/virtual-promotion that reaches LLVM LTO's cross-TU inlining quality.

## Where the gains can come from

1. **Hot cross-module direct calls are the biggest win.** The
   `call_pipeline` workload is 2.49x faster than native separate compilation
   and matches native LTO (about 1.03x by median, parity at best-case) after
   importing and inlining four tiny stages. `call_pipeline_medium` shows the
   same 1.42x native-LTO headroom and CIR parity when each stage has a
   non-trivial body. This is the canonical ThinLTO opportunity; compression
   programs simply do not contain it.
2. **Hot devirtualization coupled with inlining.** C dispatch is a
   mechanism-level win over CIR no-devirt: exact table targets + hotness +
   small closure → import/inline → jump table. It removes a 16%
   without-inlining regression and reaches native LTO parity (fresh
   measurements: 1.00x vs native separate and LLVM LTO), not beyond it.
3. **Do not devirtualize multi-target calls without inlining.** Every extra
   dispatch instruction on the hot path matters more than removing one
   indirect call. Single-target devirt is always safe; multi-target needs a
   plan to inline or specialize the arms.
4. **Import selectively, not by static size alone.** On zlib, importing six
   hot checksum helpers was runtime-neutral and cost 22% `.text`. The model's
   closure and call-count gates are necessary but not sufficient; the next
   refinement needs a cost/benefit estimate (call overhead vs code growth vs
   optimization enablement), not just size.
5. **Backend parity is a prerequisite.** The lz4 gap was a flag-propagation
   bug, not a missing optimization. The harness must compile CIR with the same
   language/target options as the native driver before comparing runtimes.
6. **C++ interface devirtualization is a small win over separate compilation
   but a loss to LLVM LTO.** Closed-world vtable promotion for a
   single-implementation interface gives ~2% by removing a monomorphic
   indirect call and inlining the target, but LLVM LTO inlines `run_iface`
   across TUs and is 1.27x faster (CIR 0.805x of LTO); the promoted loop still
   checks the vtable every iteration. The same machinery on a four-class
   uniform hierarchy loses 3%, so target count and profile shape decide
   profitability.
7. **Conditional lowering can dominate dispatch.** CIR used to lower a nested
   `?:` to a chain of select/cmov where native used branches; the Stage 4.7
   `cir.profile_step` fix removes a 42% gap and reaches parity. Before
   attributing a gap to devirtualization, check that the surrounding control
   flow has the same shape.
8. **Native LTO headroom on compression is near zero.** Cross-module
   optimization alone cannot deliver large wins on memory-bound compression.
   Dispatch-heavy, callback-heavy and interpreter workloads are better probes.
9. **Branchless lowering is the clear CIR win over LLVM IR.** On
   `select_friendly`, CIR's select/cmov form is 1.14x faster than native
   separate LLVM IR and 1.12x faster than native LLVM LTO. Branch-vs-select
   is workload-dependent: nested skewed ternary wants branches, unpredictable
   short-circuit conditions want selects. A profile-guided shape choice is
   the next step.

## Recommended next experiments

1. Add profile-guided branch/select shape selection: use branch counts or
   `__builtin_expect` to choose branches for skewed conditions and selects for
   unpredictable ones.
2. Add a benefit model to import: estimate removed call overhead from profile
   call counts, subtract code-growth and I-cache cost, and require a positive
   margin. Lua shows the current closure cap alone is not enough: one hot root
   pulled in 14 functions and 3.3x `.text` with no runtime change.
3. Extend the index to resolve local arrays/structs of function pointers and
   dispatch tables hidden behind casts (more real-world callback shapes).
4. Improve virtual promotion with call-site type profiles or PIC-style
   two-target caches; the current closed-world slot set is too coarse for
   uniform multi-class hierarchies.
5. Collect branch/call profiles (PGO instrumentation) instead of gprof
   call counts, so hotness is per call site rather than per function. For
   interpreter loops such as Lua, even call-site counts are misleading unless
   the profile also carries loop/self-time information.
6. Run the parity suite on a bare-metal Linux host to remove WSL2 frequency
   quantization from the headline numbers.
