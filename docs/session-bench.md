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

**Check native mode before scheduling a comparison.** The default baseline
`44fa9ca8` uses legacy graphs. The separately pinned `5fbc7622` uses owner
graphs v1. The single-graph generator from #1066 uses owner graphs v2.
Neither historical pin supports a matched comparison against v2. Record
startup and menu deltas as unavailable across these modes. Keep production
execution enabled. The examples below apply only to compatible pairs.

Use the same quiet Apple silicon Mac on AC power without rebooting. Keep
both inputs and all logs private. Build each revision in its own directory
with matching Release options, selected Unicorn and FEX archives and the
same list of compiled programs in `PS5_ARM_NATIVE_HEADERS`. Keep each build's
source and qualification controls intact. Record the full clean source
revision at build time. The driver records the executable digest separately
and relies on the operator to identify its source revision.

Run this same script for both builds. Use new private directories outside
version control. Supply the same two inputs in the same order. For #942,
A is Animal Well and B is The Pathless. For the final comparison regenerate
both program sets with each checkout's own generator before rebuilding.
Keep a single private nonempty recipe file listing ordered generation input
digests, tool versions and exact generator arguments with output paths
normalized. The operator must verify both generations used that recipe.
Use identical explicit CMake settings, including
`-DPS5_ARM_MEMORY_SAMPLE:BOOL=OFF -DPS5_ARM_DISPATCH_STATS:BOOL=OFF`
on both revisions so these newer controls also appear in the older cache.

Use the same three absolute paths as the [menu matrix](runtime-integration.md).
Verify the rebuilt [indexed compiler](../tools/anyps5/README.md) supports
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

Both modes of collection check the registry and every generated header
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

## Offline comparison for #942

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

Each of `a` and `b` is null for unknown compatibility, or an object with a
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
