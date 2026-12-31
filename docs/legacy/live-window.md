# Native interactive window on Apple silicon

> **Historical window diagnostics.** The standalone launch commands and private
> bundles below predate the unified workflow. Start every game through the
> [static picker](../user_interface/README.md#start-the-static-picker) with
> Automatic. See [shader setup](../user_interface/SHADERS.md) for current options.

From the repository root, point REALTIME_ROOT at the prepared realtime-33ms
bundle with the optimized, patched ARM64 Unicorn archive, collector and Vorbis
sources. The default is ../realtime-33ms. The helper pins the include and
library paths and checks required ARM64 symbols. Use a trusted Release bundle
since symbol checks alone cannot establish how a prebuilt library was optimized.
The helper requires checked FEXCore for ARM64 fallback. For offline use set `FEX_ROOT`
to an existing prefix from `experiments/fex/build.sh`.

```sh
JOBS=6 tools/build_live_window.sh
build-live-window/ps5_live --window "$IMAGE" --execute-launch --shader-library "$SHADERS"
```

For shader misses, optionally supply a [trusted compiler installation](#shared-shader-tools).
The worker and compiler binaries run with your permissions. Use a fresh
private requests directory under an existing parent for each run.

```sh
RUN=$(mktemp -d)
build-live-window/ps5_live --window "$IMAGE" --execute-launch \
  --shader-library "$SHADERS" --shader-requests "$RUN/requests" \
  --shader-exporter "$EXPORTER" >"$RUN/guest.json" 2>"$RUN/live.log"
```

The window prefers the built-in display. It starts with manual input, stereo audio,
native ARM64 execution, asynchronous GPU execution and one frame of lag. The normal
build qualification runs at launch and can take several minutes. The first
WINDOW first_presented line in stderr confirms a displayed drawable. For a
bounded measurement append `--realtime-frames 1050`. The interactive default
limit is 1,000,000 frames. Close the window to stop.

Use arrows or WASD to move. Space, Return and Z confirm or jump. X sends Circle (back or interact),
C and V trigger actions, and Escape opens options. Losing focus clears keys.
Input events go directly to the pad channel.

At the starting flower, press X to open the bulb. Once the jump prompt appears,
release X and hold Right or D while pressing Space or Z to jump out.

The display borrows the packed guest writeback buffer until Metal completes.
Its preview is capped at 960 × 540 and scaled to the window. A full display
queue or occlusion can skip a preview while guest execution continues. There
are no frame files or per-frame child processes on the normal path. Indexed
shader packs load and validate on demand unless the index is prepared.

## Shared shader tools

The window build pins `Python3_EXECUTABLE` and `PS5_WINDOW_SHADER_WORKER`.
The latter defaults to the checkout's `tools/anyps5/live_export_worker.py`.
Set the CMake path `PS5_WINDOW_SHADER_TOOLS` to a trusted binary installation.
It defaults to `shader-tools` inside the build directory. Provide these
executables under that root, using the [AnyPS5 compiler](../../tools/anyps5/README.md)
and [stage translator](../../tools/anyps5/metal/compile-modules.md) for this revision.

```text
compiler-x86-build/first_draw
metal-build/translate_stage
spirv-tools-build/tools/{spirv-val,spirv-as,spirv-dis}
apple-toolchain/mounted/Metal.xctoolchain/usr/metal/current/bin/{metal,metallib,metal-nm,air-validate}
```

The Metal lookup falls back to `32023/bin` when `current/bin` is absent.
An absolute `METAL_BIN_DIR` selects an external installation of the four
Metal tools. Keep the compiler resources with the binaries. No helper
scripts, reference capture, previous export or seed cache are required.
Keep this installation outside game directories. The launcher checks
the selected paths and symlink targets and reports the missing component
in `RT_SHADER_COMPILER`, for example `reason=missing_shader_tool_first_draw`.

For a worker independent of the source checkout, use an existing configured
window build and an absolute, host-controlled `PREFIX`. The install component
copies the worker and its Python modules. Supply the native binaries separately
under `$PREFIX/shader-tools`.

```sh
cmake --install "$BUILD" --component window-shader-worker --prefix "$PREFIX"
cmake -S . -B "$BUILD" -DPS5_WINDOW_SHADER_TOOLS="$PREFIX/shader-tools" \
  -DPS5_WINDOW_SHADER_WORKER="$PREFIX/shader-tools/anyps5/live_export_worker.py"
cmake --build "$BUILD" --target ps5_ui
```

## Automatic picker

**Automatic → Launch** runs `ps5_live --window "$IMAGE" --auto` with the
build's [shared shader tools](#shared-shader-tools). The signed static
worker inherits the same configuration. The picker supplies no shader
arguments. A trusted version 2 `optimized/index.json` beside the build
directory remains usable. An absent index permits on-demand compilation.
A malformed index stops setup. Repair the index or use a separate build
under a clean parent to leave an existing library intact.

For a clean test, point `TOOL_ROOT` at the absolute shared installation
above. Use the [Release prerequisites](../../README.md#build-and-test).
The generated checks exercise the tools and Metal readback without a game.
Use the same build directory for both launches.

```sh
umask 077
ROOT=$(mktemp -d "${TMPDIR:-/tmp}/ps5-picker.XXXXXXXX") || exit 1
BUILD="$ROOT/build"
unset PS5_WINDOW_SHADER_EXPORTER
python3 -B tools/anyps5/test_frame_export.py --worker "$TOOL_ROOT"
python3 -m pip install --target "$BUILD/deps" unicorn==2.1.4
curl -fL https://codeload.github.com/unicorn-engine/unicorn/tar.gz/refs/tags/2.1.4 \
  -o "$BUILD/deps/unicorn-2.1.4.tar.gz"
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DPS5_WINDOW_SHADER_TOOLS="$TOOL_ROOT"
cmake --build "$BUILD" --target ps5_ui automatic_renderer_test --parallel 3
ctest --test-dir "$BUILD" --output-on-failure --no-tests=error -R '^live[.]window[.]automatic_'
"$BUILD/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui"
```

Verify that `automatic_compiler` passed. It skips when the real compiler,
Metal device or required CPU backend is unavailable. The fixture compares
every output pixel across cold, projected, warm and prepared runs.

Choose the package or folder, select **Automatic** and launch. Close the
session window and wait for the picker to become idle. Select the same
source and launch again. Each compiler session owns a fresh private
`$BUILD/.shader-requests.*` directory. Keep these directories with
`$BUILD/.window-shader-store` because the store references verified exports
in place. They can contain private captures. For another cold test use a
fresh parent directory. Remove test data only after all workers exit.

An unavailable compiler leaves prepared and restored hits usable. The
first required miss reports the component in the picker's details and in
`RT_SHADER_FAILURE` on the command line. For example, check
`compiler-x86-build/first_draw` for `missing_shader_tool_first_draw`.
For an `untrusted_shader_tool_*` error, check the installation and its
symlink targets outside the selected game. Headless sessions and
checkpoint loads keep their existing explicit configuration.

### Diagnostic controls

Use the [#1490 baseline](https://github.com/coma8765/gta5-port-macos/issues/1490)
to collect private logs with controlled paths. The following runs override
the picker defaults. Set `IMAGE`, `TOOL_ROOT` and the prepared library
directory `LIBRARY` to absolute paths. Close each window cleanly before the
next command. The library-only control disables automatic tool selection.

```sh
umask 077
RUN=$(mktemp -d "${TMPDIR:-/tmp}/ps5-shader-check.XXXXXXXX") || exit 1
mkdir "$RUN/empty" || exit 1
run_shader_check() {
    "$BUILD/ps5_live" --window "$IMAGE" --auto --shader-library "$RUN/empty" \
      --shader-requests "$RUN/$1-requests" --shader-exporter "$TOOL_ROOT" \
      --shader-store "$RUN/store" >"$RUN/$1.log" 2>&1
}
run_shader_check cold
run_shader_check warm
"$BUILD/ps5_live" --window "$IMAGE" --auto --shader-library "$LIBRARY" \
  >"$RUN/prepared.log" 2>&1
python3 -B tools/shader_report.py --cold "$RUN/cold.log" --cold-requests "$RUN/cold-requests" \
  --warm "$RUN/warm.log" --warm-requests "$RUN/warm-requests" --prepared "$RUN/prepared.log"
```

Check `lookups.missing`, `exports.full` or `exports.projected` and
`completed_draws` on cold startup, `lookups.restored` after restart and
`lookups.prepared` in the control. Inspect `first_failure` and
`timings_us.draw_wait` in the [sanitized report](../../tools/shader_report.md).
Retain the cold requests for reuse. Give any retry a fresh name such as
`run_shader_check warm2`. To diagnose binary discovery only, an absolute
`PS5_WINDOW_SHADER_EXPORTER` overrides the tools root when starting the app.
Like `--shader-exporter`, it keeps the build's worker and interpreter.

Set `PS5_WINDOW_SHADER_JOBS` to a value from 1 to 8 before launching to
bound parallel Metal stage and link jobs inside the single persistent
worker. The default is 8. To compare serial and parallel compilation,
repeat the diagnostic with `export PS5_WINDOW_SHADER_JOBS=1` and
`export PS5_WINDOW_SHADER_JOBS=8`, using a fresh `RUN` for each pair.
Keep the inputs and build fixed. Compare completed draws, readbacks
and the median, p95 and maximum draw waits.

## Optimized FEX window

Use a fresh FEX prefix for this revision. The first command fetches the
pinned dependency and builds it locally. The window build uses the usual
patched Unicorn and Vorbis inputs, the source SMEM collector, checked FEX
IR and automatic CPU profile training. Keep the FEX prefix and build
directory separate from other configurations.

```sh
unset PS5_PRIVATE_SMEM_COLLECTOR
FEX_PREFIX="$HOME/.local/share/ps5-live/fex-$(git rev-parse --short HEAD)"
PS5_FEX_BUILD_ENTRYPAIR30=1 PS5_FEX_BUILD_VECTOR_BOUNDS=1 PS5_FEX_BUILD_FAST_TLB=1 \
  bash experiments/fex/build.sh "$FEX_PREFIX"
JOBS=6 tools/build_live_window.sh --fex "$FEX_PREFIX" build-live-fex
tools/run_fex_window.sh build-live-fex "$IMAGE" "$SHADERS" "$EXPORTER" "$HOME/.ps5-live"
```

The launcher checks the trusted exporter's translator and Metal tools before
opening the window. For a toolchain outside the exporter, set `METAL_BIN_DIR`
to a stable directory containing `metal`, `metallib`, `metal-nm` and
`air-validate`. Keep it available throughout play. If the translator rejects
`--inline-precise --scalar-regions`, [build the current translator](../../tools/anyps5/metal/compile-modules.md)
with target `translate_stage` and use its build directory as `$EXPORTER/metal-build`.

Supply a prepared shader library and a trusted local exporter as described
below. The exporter can run local code. The launcher enables the primary
continuous FEX JIT with the [GOAL30 preset](fexcore.md#restored-primary-fex-experiments),
capture and service reuse, asynchronous Metal with lag 1, shader preparation,
audio and keyboard input. Start from a clean FEX environment because explicit
per-feature overrides still take precedence. The window accepts manual input
from launch and runs without benchmark controls or scripted actions.

The last argument is a persistent state directory. Each launch prints its
private session path containing `live.log`, `guest.json` and shader requests.
The shared `store` under the state directory references previous exports.
Keep their directories for reuse. To preseed it, use that same `store` path
with the seeding command below.

## Shader preparation

Optimized windows and scripted realtime runs with a trusted exporter prepare
shaders asynchronously by default. A window with only a shader library
can also preload a prepared index. Manual request directories without an
exporter retain the original full-frame handoff.

To prewarm a library from trusted earlier runs, create a separate index.
Use a reference frame directory containing `pack/pack.json` from the same
exporter you plan to use. Repeat `--store` for additional private stores.

```sh
python3 -B tools/anyps5/prepare_shader_index.py --base "$SHADERS" \
  --reference "$TRUSTED_EXPORT_DIRECTORY" --store "$HOME/.ps5-live-shaders" \
  --output "$PREPARED_INDEX"
SHADERS="$PREPARED_INDEX"
```

The prepared index moves pack validation to startup. It references the
original files, so keep the source directories. Metal still creates pipeline
states on demand. Regenerate the index if its pinned packs change.

Use a trusted exporter, a fresh private request directory per run and a persistent
private directory owned by the current user. The store references published
files in the request directories. Retain those files, including any older
workspaces targeted by symlinks.

```sh
umask 077
RUN=$(mktemp -d)
build-live-window/ps5_live --window "$IMAGE" --execute-launch \
  --shader-library "$SHADERS" --shader-requests "$RUN/requests" \
  --shader-exporter "$EXPORTER" \
  --shader-store "$HOME/.ps5-live-shaders"
```

The optional store uses absolute paths. It preloads verified packs in the
background, prioritizing recently saved packs. The loader scans up to
65,536 entries or 4,096 exact records and prewarms up to 2,048 keys from
512 packs. It keeps up to four validated packs pending. The preparation
thread drains ready results with a soft 1 ms budget per submission.
A demand lookup can join the corresponding import in progress. Hits can
proceed while the loader continues. Missing, changed or evicted packs can
still require a cold export.

To start from a completed full-export session, build the
`realtime_shader_keys` target and run

```sh
python3 tools/anyps5/seed_window_store.py \
  --keys build-live-window/experiments/gpu/realtime_shader_keys \
  --index "$SHADERS" --requests "$PREVIOUS_RUN/requests" \
  --store "$HOME/.ps5-live-shaders"
```

Only index trusted local artifacts. A digest check detects a changed file
but cannot authenticate a library. Missing or stale entries fall back to
normal resolution. Startup keys take priority. Reuse across vertex ranges
requires matching compiler inputs. Storage proofs and unrecognized rewrites
stay exact-only. Triangle-list basis reuse also checks the generated expression,
interpolation, complete triangles, starting residue and unsigned bounds.
Only prepared sources pinned to the selected compiler can supply sibling
ranges at startup. When a fresh export
serves an additional range, the store records that specific target and the
source pack digest. Restoring it requires revalidating both the compiler
inputs and the current draw. Restored targets cannot create new aliases.

Prepared exports use the checkout's generator and checker for full and
projected requests, including cold retries. The optional shader store keeps
Metal build products in `artifacts-v1` across sessions. Without a store the
artifact cache lives in the request workspace. Use trusted private storage.
Keep the export workspaces referenced by the index even if you clear the
rebuildable compiler cache.

The exact shader key retains all user registers. For the decoded plain
vertex program and selectors `{0,1}`, compatible draws can move the vertex
descriptor table when both records are identical. Fragment table relocation
also requires an explicit [local instruction audit](../../tools/anyps5/README.md#reviewed-fragment-tables).
All other user words, table contents and program identities still participate
in matching. The normal range and storage-proof restrictions still apply.

The preparation thread binds cache hits and submits distinct misses to a
bounded queue. Repeated keys in one submission share a future. Across
submissions the GPU cache verifies reuse against the current draw. The
compiler worker uses an immutable snapshot. A full request carries the
registration receipt. A projection preserves the draw offsets and current
bindings for a subset of misses. Replay can proceed until the first
missing binding. It waits there for a verified result and checks the
original packet before use. Only a worker refusal of a projected request
allows a full retry for per-packet storage proofs. Invalid output stops
the submission before flip completion or publication to the store. The single
outstanding ticket and guest write fences remain in force. With preparation
and an exporter enabled, the first submission retires before the second
guest slice starts. This keeps cold startup outside that slice’s deadline.
Subsequent submissions use the configured frame lag.

Automatic starts one Python worker and prepares standard headers while
guest startup proceeds. Prepared hits can proceed during setup. The worker
has a one-minute setup deadline and sends `RT_EXPORT_SETUP` with
`elapsed_us` and a private 64-digit hexadecimal `toolchain_sha256` on
stderr when ready. Its stdin socket accepts one `P` (projected) or `F`
(full) followed by the decimal sequence and a newline. Each request has
a nine-minute reply deadline and its own `shader-export.log`. A one-byte
`N` leaves the worker ready for a full retry. A `Y` still requires the
usual capture, pack and draw validation.

Closing the session cancels pending requests and waits. Shutdown reaps
the worker and removes the session's private `exporter/` scratch directory.
Published files stay under `SEQUENCE/` or `projected/SEQUENCE/`. Start the
next session with a new request directory. Keep the store for reuse.

Use `--no-shader-prep` without `--shader-store` for the original path.
Disabling worker optimizations also disables automatic preparation.
The older `--experimental-shader-prep` spelling remains available for
explicit opt-in. Verification mode retains its existing renderer. For
scripted measurements use the same exporter and requests options with
`--realtime-gameplay` and `--benchmark-advance` in headless realtime mode.
CMake copies validation data from `tests/fixtures` to `fixtures` alongside
`ps5_live`. Include that directory when moving the benchmark executable.
Ordinary launches read neither profile. Only `--realtime-gameplay` reads
`gameplay.profile`. Its header selects the intro and checkpoint sequences,
queue, slot, display ticket, first digest frame and scripted pad action.
Each `pair` row binds one nonblack pixel count to both SHA-256 readbacks.
Only `--realtime-samples` or `--trace-menu` reads `sampling.profile`, which
sets the fragment ordinal, offset, byte count, RGBA byte count and inclusive
frame ranges for each diagnostic. Missing or malformed profiles stop the
requested diagnostic. Run `ctest -R runtime.validation_profiles` to verify
the staged fixtures.

Set `PS5_BENCHMARK_FRAME_DIGEST=1` for SHA-256 readback checks from frame 1804.
Read the following timings from stderr. Measure FPS from completion timestamps.

- `RT_FRAME.shader_prepare_us` covers preparation-thread work through enqueue.
  `shader_wait_us` measures the time replay blocked on outstanding shader work.
  It is already included in `renderer_us`.
- `RT_SHADER_WARMUP` records background imports. `RT_SHADER_WAIT` identifies
  blocked submissions.
- `RT_SHADER_PREP` includes queue delay separately from worker duration.
  Staging, export (including retries), import and publication are phases of that duration. The total can
  overlap replay. `RT_PROJECT_FALLBACK` records a full-export retry.
- `RT_EXPORT_STARTUP` reports total `setup_us` through header readiness,
  including `spawn_us`. `RT_EXPORT_WORKER` reports process reuse, the
  remaining `setup_wait_us` on demand and the separate `request_us` round trip.
- `RT_SHADER_STATS` summarizes cache hits (including range hits), store
  restores, queued unique keys, joined requests, failures, peak pending
  keys, lookup time, restore time and replay waits.

## Audio

Window sessions use the default macOS output device. Pass `--headless-audio`
to run silently. If Core Audio cannot start, the app reports the failure and
continues silently. The game’s 48 kHz sampler voices feed a bounded stereo
queue with pitch, looping, per-voice and submixer gains. Spatial processing
and reverb are not implemented. The guest-side output buffer remains silent.

Audio pending changes to Stereo 48 kHz once the device callback has consumed
the first nonzero sample. Slow guest execution and shader stalls can cause
gaps. On exit, the AUDIO summary reports stereo frames accepted, consumed,
dropped on overflow and filled with silence on underrun.

## Timing

- FPS counts actual drawable presentations over elapsed wall time, including stalls.
- Guest CPU is elapsed guest and service time, including waits. GPU is the
  renderer's reported Metal duration. Neither is a utilization percentage.
- Shader stalls include pack validation and shader requests. The HUD shows
  active wait time separately from the cumulative completed wait time.
- The final WINDOW line on stderr gives average CPU enqueue, encode, drawable
  wait and amortized HUD update costs in microseconds per encoded frame.
  The p95 covers encoding plus drawable wait in 10 µs buckets capped at 10 ms.
  The two ge_2ms counters count slow CPU encode/wait and display GPU samples.
  Display GPU duration uses valid Metal command timestamps. These workloads
  overlap. They exclude OS composition and do not measure input-to-photon latency.

After closing a continuously visible session, run
`awk -f tests/integration/animal_well/check_window.awk "$RUN/live.log"`.
Exit 0 means average CPU and display GPU work summed to less than 2 ms.
Exit 1 means the mean missed that budget. Exit 2 indicates an incomplete
measurement or skipped/failed encoding. Check the shown count separately
since a committed drawable may never reach the display.

## CPU requirements for movement

FEX and Unicorn use the encoded first source for two-byte VEX register
VMULSD and for VADDSS with a memory operand. The latter affects contact
checks in gameplay. For example, a floor starting at 152 with width 16
must end at 168 regardless of the previous destination register value.
Rebuild older checked FEX dependencies with
`bash experiments/fex/build.sh /path/to/new-prefix` and configure CMake
with `-DFEX_ROOT=/path/to/new-prefix`. No trace option is needed for the fix.

## Menu motion diagnostics

Add `--trace-menu NEW_DIR` to a realtime launch to save private diagnostic
data. The directory must not exist. In the window this preserves controller
input. For a reproducible Animal Well menu run, use a headless benchmark
with an existing prepared shader index and exporter. Use a fresh run path.

```sh
run=$(mktemp -d)
build-live-window/ps5_live "$IMAGE" \
  --execute-launch --experimental-realtime "$INDEX" \
  --headless-audio --realtime-gameplay "$run/obs" --benchmark-advance \
  --benchmark-neutral --compact-readbacks --realtime-frames 1844 \
  --shader-requests "$run/requests" --shader-exporter "$EXPORTER" \
  --trace-menu "$run/trace"
python3 tools/menu_trace.py "$run/trace"
```

`--benchmark-neutral` consumes scripted steps but supplies a neutral pad to
the guest. It requires tracing and `--benchmark-advance`. Do not use it for
gameplay progression tests. The benchmark still verifies the exact frame pair
before advancing. Diagnostic compression and I/O affect timing.

- Frames 962–975, 1830–1843 and 2010–2025 save available 3840×2160 RGBA
  readbacks as zlib streams. The example stops before the last range.
- At 969–970 and 1829–1833 the guest trace records decimal return PC,
  function, argument and optional divisor in headerless CSV. The renderer
  saves the 1456-byte fragment buffer at slot 1 for draw index 69 only when
  its packet offset matches the observed menu pass.
- The offline tool checks the 21 vertical positions against the captured
  modulo arguments, reports the three rightmost positions and compares the
  phase against linear and squared time. It measures mean blue intensity
  in the upper-right patch. Missing or ambiguous evidence fails analysis.

Keep these files local. They contain guest memory and rendered images.

### Service resolution

Interactive progression and scoped launch keep existing native bindings first.
Both then offer compatible local handlers, reviewed AnyPS5 adaptations and
explicit offline handlers in that order. A selected handler runs once. A
validation failure never retries a call that might have changed guest state.
Unknown imports stay deferred until called and stop with a diagnostic if no
safe handler exists.

Both catalogs include AGC size and shader queries, packet recording,
driver diagnostics, bounded libc operations and offline platform calls.
The interactive profile can reuse scoped packet encoders on fixed command
buffers. Buffer exhaustion still fails, and a recorded packet needs separate
submission and rendering support. The live file provider reads only the
session content tree. Legacy AudioOut uses a muted endpoint. Offline save
operations can return errors and never publish or delete user data.

The registry and dispatch tests use groups of 20 imports. Run them with
`ctest --test-dir build -R runtime.progression_batch --output-on-failure`
after building `progression_batch_test`. They verify binding identity,
priority, and dispatch slots. Runtime behavior is covered separately by
the individual service tests.

GetMemoryStat uses the AnyPS5 three-field layout. Event properties are
discarded, with one open event per session and no network or trophy changes.
Start a fresh scoped session when upgrading from pre-services16 checkpoints.

Set `PS5_TRACE_SERVICES=1` for interactive import identities, first calls and
per-trap counts on stderr.

### Paused capture experiment

Set `PS5_CAPTURE_REUSE=1` for optimized live capture to borrow the current
submission’s reduced commands during sampled backing capture and the
fragment storage fallback. The fallback validates the immutable submission
once per pass and resolves each draw’s current shader and descriptors.
Guest bytes, ownership and visibility are checked again at each capture.
Unset the variable or set it to `0` for the control path.

### Source SMEM collector qualification

The source collector is opt-in. Keep the usual Unicorn and Vorbis inputs.
The helper can build this configuration without a private collector bundle.

```sh
unset PS5_PRIVATE_SMEM_COLLECTOR
PS5_SOURCE_SMEM_COLLECTOR=ON JOBS=2 tools/build_live_window.sh build-source
cmake --build build-source --parallel 2 --target dynamic_vertex_capture_engine_test \
  smem_plan_test smem_ranges_test smem_qualification_test
ctest --test-dir build-source --no-tests=error --output-on-failure \
  -R '^runtime\.(dynamic_vertex_capture_engine|smem_plan|smem_ranges|smem_qualification)$'
```

For a manual CMake configuration add `-DPS5_SOURCE_SMEM_COLLECTOR=ON
-DPS5_PRIVATE_SMEM_COLLECTOR:PATH=` to the normal live flags. Selecting
both collectors is an error. To return to the private build, set the source
option to OFF and supply the private directory again.

During live draw recording the collector checks the paused DCB, reduces
the current register stream and plans fragment scalar reads. Geometry
and compute fills retain their own validation. Every requested view must
resolve in the staged capture before publication. A failed proof sets
the descriptor failure reason and prevents live continuation, even if
legacy diagnostic enrichment succeeds. Offline inputs cannot authorize
guest reads. Scope qualification to the programs and frames actually
validated. Passing the synthetic controls alone does not establish gameplay.

## Interactive crash checkpoints

Window launches with a fresh shader request directory record guest controller
samples in `requests/window.pad` under the session directory. The guest thread
flushes a complete line on each successful frame retirement. A process crash
can leave a partial last line, which replay ignores. Keep the session private.

To replay through the last complete frame, use the same build, game image and
settings and set `PS5_WINDOW_REPLAY` to the previous file's absolute path
for one launch. The new session writes a separate journal. Live controls take
over after the recorded samples. A mismatch in guest poll count stops replay.
Timing and external state can still cause divergence. This replays from startup
and does not serialize CPU, GPU or save-file state.

For an orderly service failure, inspect `guest.json` in the same directory.
A failed single NGS2 voice run includes `service_checkpoint.voice_command`
when its 16-byte record is readable.
