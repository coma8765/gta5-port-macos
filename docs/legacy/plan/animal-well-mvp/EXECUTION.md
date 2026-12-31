# Execution experiments and performance diagnosis

> **Earlier CPU comparisons.** Launch this title through
> [Automatic](../../../architecture/README.md). The historical engine
> choices below describe experiments on specific revisions.

Use this guide with [the MVP plan](PLAN.md). Keep the current checked launch path operational while testing faster alternatives. A candidate can earn a performance comparison only for workloads on which it produces equivalent guest results.

## D1. Compare three execution paths

The [existing CPU measurements](../../../../experiments/cpu/README.md) identify concrete failures. Concurrent Unicorn engines lost locked increments. The Rosetta TLS probe stopped on an illegal instruction, a fault surfaced as a host signal and the requested JIT text address moved. The earlier short tick cannot establish gameplay speed. Reproduce these cases before attempting a larger workload.

| Candidate | First experiment | Stop condition |
| --- | --- | --- |
| Serialized reference | Run the current generated programs and record boundary results, memory changes and service order | A previously checked result changes |
| Separate x86-64 Mach-O worker under Rosetta | Link a generated program with a small import bridge. Compare linked text and mapped code. Record requested and observed addresses. | Missing TLS isolation, unrepresentable guest faults, mapping conflict or unsupported instruction |
| Native ARM64 dynamic translation | Translate the hottest measured scalar or vector block. Exit to the reference engine at an unsupported operation with exact guest state. | Any state mismatch, stale translation, incorrect exception or missed cancellation |

1. Generate a small image with executable code, read-only data, writable storage, two thread-local values, one callback and one deferred dependency. Use the same logical image and deterministic input on each path. Compare module-relative addresses when bases legitimately differ. Check absolute guest pointers wherever the ABI exposes them.
2. Record section alignment, permitted access, relocation targets, stack alignment and startup registers. Confirm that text relocation preserves PC-relative data and call targets. Loading must fail cleanly on incompatible fixed ranges. Keep the original input immutable.
3. Probe scalar FMA, vector upper lanes, source and destination aliasing, TLS, flags, atomics, faults and resume individually. Distinguish advertised features from verified behavior. Use only tested instruction forms. One unsupported form must stop or transfer to a checked fallback with the guest PC intact.
4. For an x86-64 worker, measure process startup, shared memory access, service round trips and cancellation separately. Exchange guest addresses, validated lengths and session IDs across the bridge. Keep host pointers private to each process. Compare a batch of 64 service calls against the same calls individually, preserving visible order and callbacks.
5. For native translation, start with a bounded in-memory block cache. Collect execution frequency and compile time per block. AOT candidates are stable blocks with high repeated cost. Test code replacement at the same address, permission changes, invalidation during execution and re-entry after a service callback.

**Decision.** Apply the correctness and timing thresholds in the parent plan. A failure in the optional worker does not block the existing launch path. Publish a matrix of passed, failed and untested capabilities. Report the portion of guest time spent in fallback alongside speedup.

## A1. Make runtime progress repeatable

- Track each module through mapping, relocation, initialization, active use and teardown. Initialize in verified dependency order. For a module observed to start on demand, preserve its arguments and result, avoid duplicate constructors, and test re-entry and partial failure. Verify a fresh session cannot inherit an old handle or TLS value.
- Record each service contract by module, import identity and ABI. Include argument widths, result registers, valid memory ranges, state transitions, supported errors and cancellation behavior. Keep platform behavior in services and observed caller checks in the launch profile.
- For asynchronous work, distinguish acceptance from completion, output visibility and notification. Test an early poll, cancellation, duplicate completion and Stop followed by restart. A silent audio model can advance the guest when its state is verified. It cannot demonstrate audible playback.
- At the current 36-byte copy, determine whether the stop is an ABI mismatch, unmodeled range, missing instruction or exhausted budget. Compare the actual caller and next return with a generated regression. A bypass specific to the copy length would hide the next unsupported case.

For an opt-in headless progression run, append `--headless-audio` to
`ps5_live IMAGE --execute-launch --dynamic-agc --continue-submissions NEW_DIR`.
After a verified suspend, the mode uses the existing session NGS2 handles for
system and rack queries, voice lookup, port info, and supported voice control
and command records. It keeps logical gain, pitch, routing and playback state
and validates audio block metadata against owned guest memory. It does not
read PCM, synthesize sound or open an audio device. The JSON report counts
checked returns under `headless_audio_calls`. Unknown imports or malformed
command records still stop at their checked boundary. The normal startup path,
registered graphics completions and session save isolation are unchanged.

After the same live suspend, controller light-bar changes, light-bar reset and
vibration update the connected virtual pad. These calls validate the imported
service, connected handle and typed payload. They leave the pad input sample
untouched and perform no host peripheral I/O. The report counts their verified
returns under `pad_feedback_calls`.

### Default Metal launch and legacy verification

`BUILD/ps5_live IMAGE --execute-launch` selects in-process real-time Metal.
By default it reads `optimized/index.json` from the directory containing BUILD.
Pass `--shader-library CACHE` immediately after the mode for another directory.
Existing `--experimental-realtime CACHE` invocations remain supported.

Use `BUILD/ps5_live IMAGE --execute-launch --legacy-gpu-support` for the
original launch flow without the shader index. Put the selector before any
original launch options. The dedicated capture, dynamic AGC verification and
shared-memory UI protocols remain available with their existing arguments.


Use a signed Release build with the private SMEM collector configured. Build
`ps5_live` and `realtime_shader_keys`. Prepare a local shader index from accepted
capture directories with verified shader packs. Keep the source directories
available while launching. The runtime selects a translation using the current
draw's shader code and inputs, then supplies current guest resource bytes to
Metal. An unknown shader variant stops the run.

```sh
python3 -B tools/anyps5/realtime_shader_index.py \
  --keys BUILD/experiments/gpu/realtime_shader_keys --output CACHE ACCEPTED_DIRS...
BUILD/ps5_live IMAGE --execute-launch --shader-library CACHE \
  --headless-audio --realtime-frames 150
```

The experiment emits an `RT_FRAME` JSON record on stderr after each Metal
completion, guest resource and label write, and checked submission return.
Use flips 1–30 for warm-up and 31–150 for the throughput measurement.
`--realtime-samples NEW_DIR` saves packed RGBA readbacks for flips 1, 21, 962,
and 963 when reached. These are headless readbacks. Keep sample and source
files private.

The ordered Metal path checks the multiply blend, equal-size RGBA8
bindings and the fragment program's zero-input path. It requires a red-only
sample, an execution-mask branch that skips nonzero shading for zero red,
and an opaque black export on that path. It follows the
sampled version back through an optional horizontal and vertical filter
pair. A transparent clear followed by a decoded GBA-only alpha composite
leaves red unwritten. In that case the multiply preserves scene RGB and
updates alpha. When masked tiles precede the composite, the composite's
constant red fills uncovered texels using destination alpha. Opaque black
tiles remain black even when the entire plane is dark. Unknown producer
chains use ordinary blending.

The generated Metal regression checks these cases. For private validation
compare menu readbacks 962 and 963, check the flower at 1899 and exercise
an opaque blackout. A deliberately omitted red plane with the same
transparent clear and GBA-only history remains indistinguishable.
The intro may contain colored pixels well before the menu. The automatic input
test ignores those earlier frames and still requires the exact menu readback.

### Stepping a headless gameplay session

With the real-time option and silent audio enabled, add
`--realtime-gameplay NEW_DIR --realtime-frames N` for the experimental
menu and input test. This mode requires a fresh directory, a matching
menu readback at submission 963, and the local shader export service
for new shader variants. It sends Cross at the verified menu. Each
subsequent changed nonblack image emits `RT_DECISION N` on stderr.
Write `NEW_DIR/N/step-control` atomically within ten minutes. Its two
newline-terminated lines contain the action and the lowercase SHA-256
of that frame's `registration.json`, including the final newline.

Use `advance`, `stop`, `cross`, `right`, or `jump-right`. Cross lasts one
pad sample. Right holds D-pad right and full positive left-stick X for
24 retired frames, including repeated and black frames. The combined
action starts both together. The next decision follows the hold.
`PAD_RELEASE` reports the sample count. These inputs do not prove visible
movement.

The [automated integration runner](../../../../tests/integration/animal_well/README.md)
drives the pad, checks submission and input evidence, and can export a timestamped video.

Add `--compact-readbacks` to store changed intro and post-menu images as
zlib-compressed RGBA8 in `pixels.z`, with the uncompressed SHA-256 in
`hash`. This omits full submission and tiled copies for these images.
The menu and shader requests keep their normal capture formats.

## E2. Record comparable runs

Create a private manifest per run. The fields below are a proposed reporting format. Instrumentation that does not yet exist must report unavailable measurements explicitly.

| Group | Record |
| --- | --- |
| Build and host | Commit, build mode, compiler, macOS version, chip, selected GPU, display refresh, power mode and memory limits |
| Workload | Private image digest, guest mode, backend, fixture or scene ID, input trace digest, start and end events, warm-up policy and cancellation limits |
| Cache state | Separate CPU translation, shader and pipeline cache states, hit and miss counts, compilation time, evictions and fallback-copy bytes |
| Outcome | Highest verified milestone, first failure, exit reason, frame and dispatch counts, source integrity, worker shutdown and trace overhead |

Run one guest at a time. Confirm worker shutdown before launching again. Use a fresh application cache directory for a cold run and reuse that exact directory for a warm run. Leave system caches alone and mark their state unknown when it cannot be controlled. Keep frame validation runs separate from heavily instrumented timing runs.

### Trace a missed frame

Use a common session ID and monotonic host timestamps. Correlate guest tick, queue sequence, draw index, resource generation, command buffer, flip ID and presentation event. Calibrate GPU timestamps before comparing them to the host clock. Avoid adding overlapping CPU and GPU intervals.

| Symptom | First comparison | Next probe |
| --- | --- | --- |
| No submission | Last verified return versus the next stop | Inspect CPU instruction, service, wait reason and remaining budget |
| Submission without a draw | Decoded packet history versus required state | Locate the first unknown register, missing producer or unhandled command |
| First-use pause | Cold versus warm time for the same variant | Separate shader translation, pipeline creation and time waiting for compilation |
| GPU idle while CPU is busy | Translation misses and time in services | Compare block reuse, service crossings and command encoding |
| GPU busy or memory growing | Resource lifetime and bytes moved per frame | Count alias invalidations, conversions, readbacks and frames awaiting retirement |
| GPU completed but no image | Target generation versus requested flip and drawable | Check display registration, cancellation, missing drawable and presentation callback |
| Controls feel delayed | Input sample to guest poll to presented frame | Compare one, two and three frames in flight with the same input trace |

### Confirm a regression before attributing it

1. Use isolated Release builds of the baseline and candidate. Alternate runs with identical cache policy, input and scene boundaries. Check equivalent output first. A run that renders fewer draws, drops frames or never presents is not a speedup.
2. Use the parent plan's three-run minimum and 5% investigation threshold. For a timing comparison, compute the spread of per-run p95 values as (maximum − minimum) / median. Treat spread above 3% as a proposed noise warning. Stabilize the workload and collect more runs before attributing the change.
3. If the regression repeats and appears monotonic, bisect first-parent revisions using the same recipe. Skip unbuildable or incomparable revisions. Retest the adjacent good and bad candidates in alternating order. Otherwise compare specific changes independently.
4. Publish only aggregate metrics and generated reproductions. Keep guest bytes, addresses, screenshots and raw trace files private. Record the chosen default, the rejected alternative and a rollback condition.
