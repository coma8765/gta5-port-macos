# Common session startup benchmark

Measure elapsed wall time from starting a fresh `ps5_live` process through
exit at its first validated graphics packet. This includes cached CPU
qualification, loading and shutdown. One guest packet has been observed
at this boundary. Zero submissions have retired and zero frames have been
rendered. The process stops before dispatch. This measurement says nothing
about frame rate, draw coverage, menu compatibility or input latency.

GPU time and presentation rate are unavailable at this stop. Both fields
are null. For a separate matched menu workload, use Metal execution
timestamps for GPU intervals and host presentation timestamps for displayed
frames. Count actual presentations independently of packets and offscreen
renders. If either revision lacks a usable menu, report the comparison
as unavailable and describe candidate compatibility separately.

## First-submission diagnostic without rendering

Use the [prepared worker for the selected image](../benchmarking/README.md#time-the-prepared-worker).
In a static build the generic `build/ps5_live` has no linked program.
With `worker` set to the matching signed executable, run locally.

```sh
python3 -B tools/first_submission.py "$worker" "$ANIMAL_WELL" --native-arm64
```

[The diagnostic](../../tools/first_submission.py) always requests a native
ARM64 session and verifies admission. Its optional `--native-arm64` switch
also requires evidence of executed precompiled instructions. Omit the switch
for a first-touch worker. Both cases stop at the first graphics packet
before dispatch, with zero retired submissions and zero rendered frames.
Keep private applications local. Use a generated guest in CI.

The JSON reports three nested elapsed intervals in milliseconds. `wall_ms`
covers process launch through exit, including CPU qualification. `session_ms`
covers the scoped execution loop. `engine_ms` sums completed guest engine runs,
including any fallback inside them. These are instrumented elapsed times.
Use the matched benchmark below for native coverage and revision comparisons.

## Historical revision comparisons

[The comparison driver](../../tools/session_bench.py) pins two earlier
revisions. Check the graph version before scheduling a comparison.
The default baseline
`44fa9ca8` uses legacy graphs. The separately pinned `5fbc7622` uses owner
graphs v1. The single-graph generator from #1066 uses owner graphs v2.
Neither historical pin supports a matched comparison against v2. Record
startup and menu deltas as unavailable across these modes. Keep production
execution enabled. For #942 collect absolute candidate results only.

## Animal Well evidence for #942

The sole live owner for #887 supplies the final integrated Release evidence.
Use Animal Well alone as `$AW`. No second guest or baseline launch is
required. Reserve an idle window. The collector takes the exclusive benchmark lock
itself, so wrapping it in the shared peer lease would block it. Use a new
private output directory outside Git. The following commands are for the
live owner after integration. Set `$TRIAL_COMMIT` to the full clean revision.
Run the updated tools from their own checkout against the existing fresh
candidate build. Keep the generation recipe described below and use the
exact indexed tools from the final session.

For a direct combined program, point `$TRIAL_BUILD` at the directory
containing `CMakeCache.txt` and `ps5_live`. The collector reads the absolute
`PS5_ARM_NATIVE_HEADER` path with empty `PS5_ARM_NATIVE_HEADERS` and no
`native_registry.hpp`. Leave fixed pages and service resume as built. Their
settings remain part of the comparison. The archive contains one header
digest, one program identity and a null registry digest. A registry build
remains valid with `--single`. Paired controls still require the registry.

Use Python 3.10 or later for the shared [ARM coverage checker](arm-native.md).
Generate the combined header with the final checkout before rebuilding.
For generators that emit `PS5_ARM_IMAGE_RANGE`, the range must be present
and valid. For generators supporting `--fallback-log`, freshness includes
`native_warm.py`. Record any checked-miss log digest and generation options
in the private recipe. Regenerate and rebuild if the generator changes.

```sh
python3 -B tools/session_bench.py --wait 5400 \
  --single --native-recipe "$PRIVATE/native-recipe.txt" \
  --indexed-first-draw "$PS5_INDEXED_FIRST_DRAW" \
  --indexed-spirv-val "$PS5_INDEXED_SPIRV_VAL" \
  --indexed-translate-stage "$PS5_INDEXED_TRANSLATE_STAGE" \
  "$TRIAL_BUILD" "$TRIAL_COMMIT" "$AW" "$PRIVATE/aw"
```

The collector excludes one warmup (`a-0`) and measures three startup
samples by default (`a-1` through `a-3`). Keep the complete archive.

Each candidate run, including warmup, must have one consistent sequence-zero
`ARM_NATIVE`, `ARM_OWNER` and `FEX_FRAME` sample from the final checked
engine. Earlier qualification engines do not contribute. At least 98% of
**all guest instruction charges** must be precompiled in every run. Require
positive owner runs and zero rejected validations. Adapter runs may coexist
with owner runs. The pinned baseline and paired controls retain their prior
admission checks.

The offline report rechecks the raw counters and includes the precompiled,
checked, other and total charges, precompiled percentage, rejection count
and owner and adapter runs for each measured sample. Report them alongside
the startup spread. The charge share does not measure presentation rate.
Older candidate archives missing these counters cannot pass the audit.

Report errors and interruptions from `progress.json` separately. Failed
series cannot produce a valid report. Add the optional `menu.json` described
below from the owner's separate common-session evidence. Use only slot
`a` and omit `b`. If timing is unavailable, record the observed compatibility
with empty samples. With repeated counts or GPU intervals but no host
presentation clock, set `host_present_ns` to null throughout. This leaves
presentation count and FPS unknown. Keep menu, navigation, confirmation
and restart evidence for sign-off.

Run this step offline. The output contains private environment details.

```sh
python3 -B tools/session_report.py --single "$PRIVATE/aw" > "$PRIVATE/aw-report.json"
```

Report the absolute startup samples, median and range, menu compatibility,
submitted and rendered counts, available Metal intervals and actual host
presentation rates separately. Share only reviewed aggregates and sanitized
environment details. Null deltas and their reasons describe comparison
availability independently of the candidate measurements. If an existing
matching single-input archive for `44fa9ca8` is available, insert its directory
before `"$PRIVATE/aw"` in the offline command. The checker requires the same
conditions as paired controls and rejects malformed evidence. A mismatched
menu window leaves startup results intact. Never use historical 24.08 FPS
as a substitute baseline.

## Build conditions and existing paired controls

Use the same quiet Apple silicon Mac on AC power without rebooting. Keep
all inputs and logs private. Build each revision in its own directory
with matching Release options, selected Unicorn and FEX archives and the
same list of compiled programs in `PS5_ARM_NATIVE_HEADERS`. Keep each build's
source and qualification controls intact. Record the full clean source
revision at build time. The driver records the executable digest separately
and relies on the operator to identify its source revision.

For existing paired controls outside #942, run this same script for both
builds. Use new private directories outside version control. Supply two
distinct inputs in the same order. Regenerate both program sets with each
checkout's own generator before rebuilding.
Keep a single private nonempty recipe file listing ordered generation input
digests, tool versions and exact generator arguments with output paths
normalized. The operator must verify both generations used that recipe.
Use identical explicit CMake settings, including
`-DPS5_ARM_MEMORY_SAMPLE:BOOL=OFF -DPS5_ARM_DISPATCH_STATS:BOOL=OFF`
on both revisions so these newer controls also appear in the older cache.

Use the same three absolute paths as the [menu matrix](runtime-integration.md).
Verify the rebuilt [indexed compiler](../../tools/anyps5/README.md) supports
global windows before collecting evidence. The example uses a shell array.

```sh
common=(--native-recipe "$PRIVATE/native-recipe.txt"
        --indexed-first-draw "$PS5_INDEXED_FIRST_DRAW"
        --indexed-spirv-val "$PS5_INDEXED_SPIRV_VAL"
        --indexed-translate-stage "$PS5_INDEXED_TRANSLATE_STAGE")
python3 -B tools/session_bench.py "${common[@]}" "$BASE_BUILD" \
  44fa9ca8c2d27cf79fcab759d5c33bac4a44f2069515a97ecf1f8b1dc89ad1b0 \
  "$A" "$B" "$PRIVATE/base"
python3 -B tools/session_bench.py "${common[@]}" "$TRIAL_BUILD" "$TRIAL_COMMIT" \
  "$A" "$B" "$PRIVATE/trial" --baseline "$PRIVATE/base/results.json"
```

The runner strips inherited `PS5_*` and `DYLD_*` variables, then forwards only
the three specified compiler paths. It compares resolved paths and SHA-256
digests and rechecks them before each run. Supplying the environment cannot
establish that the pinned baseline implements indexed compilation. Startup
stops before compiler use. Omit all three only for startup-only controls.

Both modes of collection check every generated header and any registry
against the checkout's owner graph version. Regenerate after changes to
`arm_native.py`, `native_fp.py` or `native_graph_emit.py`, then rebuild.
Both archives must record the same graph emitter digest and execution
mode. Old archives without that evidence cannot establish comparability.
Without a recipe, comparison also requires byte-identical headers and paths.
With a recipe, each archive retains its exact header hashes, paths, registry
and scalar generator hashes. Cross-revision comparison matches recipe,
ordered immutable guest spans and entries instead of generated block bodies.
Registry includes must agree with the configured headers. Timestamp checks
and the scalar source operand check catch stale builds but cannot prove
binary provenance. Keep clean build records. All other settings still match
exactly. Do not change cache options or loosen matching to obtain a delta.

The driver holds the shared benchmark system's exclusive lock. Use
`--wait N` to wait up to N seconds for the lock. The driver checks
for other runners before launch and samples process load every five seconds.
Brief overlaps and other workloads can escape detection. Inspect the load
and thermal records before drawing conclusions. Coordinate an idle window
and repeat both series if conditions differ.

Each series starts with an excluded warmup of A then B. Three measured
A/B pairs follow by default (`--runs N`, minimum two). Each measured run
must hit the qualification cache. The OS file cache can vary. There is no
shader library, saved session or persistent rendering cache at this stop.
The automatic CPU policy must show compiled ARM64 execution and validated
entries. The report includes FEX continuation work. Any invalid sample
interrupts the series. Inspect private stdout, stderr and progress.json,
then start a new series after resolving the error.

Compare only completed results. Check the two packet lengths per title,
environment, individual samples, median, minimum, maximum and failures.
Deltas are candidate minus baseline in milliseconds. Packet length alone
cannot prove identical content. Review any change in guest work separately.
Keep menu, navigation, confirmation and restart evidence from the common
session test separate. Require those checks before parity sign-off. Historical
gameplay numbers from the [SSH frame benchmark](ssh-bench.md) use a different
launch mode and window.

## Offline comparison for paired controls

Run the following from the checkout containing the checker. It reads existing
private archives only. It does not start a session or collect measurements.

```sh
python3 -B tools/session_report.py "$PRIVATE/base" "$PRIVATE/trial"
```

For the separate owner-v1 control, supply the following full revision as
the baseline driver's revision and pass it explicitly to the checker.

```sh
pin=5fbc7622cf16c2318e57d0fa988e0ae838f3aeeeb581daf6034c7a37f9d6bd73
python3 -B tools/session_report.py "$PRIVATE/base" "$PRIVATE/trial" --baseline-revision "$pin"
```

Keep each original `results.json` beside its `a-0`, `b-0`, … directories with
`stdout` and `stderr`. The checker requires the selected baseline, distinct
binaries, matching Release environments and ordered inputs, checked FEX,
and repeated samples. It rechecks packet and native counters against the
logs and requires one qualification cache hit per measured run. Startup
deltas are in milliseconds. Inspect archived thermal and load records,
build provenance and milestone equivalence separately. A matching packet
length cannot establish that the same content was rendered.

### Optional private menu evidence

The startup driver produces no menu evidence. To audit a separately observed
menu workload, place a `menu.json` beside the corresponding `results.json`.
Use `revision`, `binary` and `context` from the associated startup archive
as its identity after verifying that the build, inputs and environment
match. Actual menu arguments belong in each slot's `options`.

Each included slot is null for unknown compatibility, or an object with a
boolean `compatible` and an array `samples`. Use an empty array for a
compatibility observation without timings. For measured slots also include
the following fields.

- `workload` is a SHA-256 digest of the same reviewed workload definition,
  including menu state, input sequence, resolution and measurement window.
- `options` lists ordered menu arguments starting with `--execute-session`,
  with automatic CPU selection, `--validate-runtime` and `--extended-mappings`.
  Record `cache` as `warm` or `cold`. Both settings must match exactly.
- `indexed` records the three actual menu environment names, each with its
  resolved `path` and `sha256`. Verify these against the menu launch and
  tools independently. Measured menu slots require this identity to match
  the startup context and require regenerated program evidence. Leave
  unsupported baseline slots unmeasured, even if the candidate works.
- Include at least two samples. Each contains integer counts `submitted`
  and `rendered`, `error` set to null, `gpu_ms` as a positive Metal interval
  or null throughout, and `host_present_ns` as strictly increasing integer
  host timestamps for actual presentations within the window.

Guest, runtime and GPU durations from frame telemetry cannot replace
presentation timestamps. Only host presentations contribute to FPS. N timestamps span N−1 intervals.
The checker reports median and range across runs, counts per sample, and
candidate minus baseline FPS only for matched measured menus. A missing
baseline menu leaves that delta null. Compatibility remains a separate
operator observation requiring menu, navigation, confirmation and restart
evidence. Neither the checker nor the historical 24.08 FPS establishes
parity. Keep all input files and reports private.
