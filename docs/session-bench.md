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

Use the same quiet Apple silicon Mac on AC power without rebooting. Keep
both inputs and all logs private. Build each revision in its own directory
with matching Release options, selected Unicorn and FEX archives and the
same list of compiled programs in `PS5_ARM_NATIVE_HEADERS`. Keep each build's
source and qualification controls intact. Record the full clean source
revision at build time. The driver records the executable digest separately
and relies on the operator to identify its source revision.

Run this same script for both builds. Use new private directories outside
version control. Supply the same two inputs in the same order. For #942,
A is Animal Well and B is The Pathless.

```sh
python3 -B tools/session_bench.py "$BASE_BUILD" \
  44fa9ca8c2d27cf79fcab759d5c33bac4a44f2069515a97ecf1f8b1dc89ad1b0 \
  "$A" "$B" "$PRIVATE/base"
python3 -B tools/session_bench.py "$TRIAL_BUILD" "$TRIAL_COMMIT" \
  "$A" "$B" "$PRIVATE/trial" --baseline "$PRIVATE/base/results.json"
```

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

Keep each original `results.json` beside its `a-0`, `b-0`, … directories with
`stdout` and `stderr`. The checker requires the pinned baseline above, distinct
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
- `options` lists ordered menu arguments. `cache` records `warm` or `cold`.
- Include at least two samples. Each contains integer counts `submitted`
  and `rendered`, `error` set to null, `gpu_ms` as a positive Metal interval
  or null throughout, and `host_present_ns` as strictly increasing integer
  host timestamps for actual presentations within the window.

Only host presentations contribute to FPS. N timestamps span N−1 intervals.
The checker reports median and range across runs, counts per sample, and
candidate minus baseline FPS only for matched measured menus. A missing
baseline menu leaves that delta null. Compatibility remains a separate
operator observation requiring menu, navigation, confirmation and restart
evidence. Neither the checker nor the historical 24.08 FPS establishes
parity. Keep all input files and reports private.
