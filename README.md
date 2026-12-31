# PS5 platform experiments for macOS

Live guest execution on Apple silicon starts in native ARM64 code.
The standard Release build compiles code on first use. The optional
[static build](docs/architecture/STATIC_COMPILATION_ARCHITECTURE.md)
prepares a signed worker for a specific executable and its libraries.
Both paths require an admitted ARM64 session before the first dispatch.
Checked FEXCore and Unicorn handle fallback from that session. Standalone
reference engines are reserved for synthetic controls and differential tests.

The [project status](docs/STATUS.md) summarizes reported results and open work.
The [agent instructions](AGENTS.md) cover planning, testing and review.

| Guide | What you can do |
| --- | --- |
| [Testing](docs/testing/README.md) | Run focused checks and identify missing or skipped tests. |
| [Benchmarking](docs/benchmarking/README.md) | Measure startup and compare two revisions under the same conditions. |
| [User interface](docs/user_interface/README.md) | Try the generated scene, select a source or replay a capture. |

See [interactive Metal playback](docs/legacy/live-window.md) for the window controls,
trusted shader library setup and optional persistent store. Optimized windows
prepare shaders by default. Use `--no-shader-prep` for the previous path.

See [offline GPU replay](docs/legacy/offline-gpu-replay.md) to capture submissions after a guest checkpoint, inspect dependencies and export Metal readbacks.

Use the [indexed GPU submission analyzer](tools/analyze_gpu_submission.md) to replay a saved planner rejection and inspect later packets without running a game.

See the [live shader report](tools/shader_report.md) to compare a cold launch, warm restart and prepared control. Use [offline shader analysis](tools/analyze_shaders.md) to inventory embedded GPU programs, check direct Metal translation and compare against saved draws.

## Build and test

Use an Apple silicon Mac with Rosetta, Xcode 26.5 (Apple Clang 21.0.0 build 2100.1.1.101), CMake 3.22 or newer and native Python 3.9 or newer. The guest assembler targets freestanding x86-64 ELF. The build uses LLD, llvm-readobj and llvm-objcopy from Android NDK 23.1.7779620 (LLVM 12.0.8). Install that side-by-side NDK through Android Studio or point `-DFIXTURE_LLVM=/path/to/bin` at its host tools. No Android runtime or target libraries are linked.

```sh
python3 -m pip install --target build/deps unicorn==2.1.4
curl -fL https://codeload.github.com/unicorn-engine/unicorn/tar.gz/refs/tags/2.1.4 \
  -o build/deps/unicorn-2.1.4.tar.gz
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Fresh native Apple silicon Release builds include checked FEXCore by default.
The first configure fetches the pinned FEX sources and builds them under
`build/deps`. For offline configuration, pass `-DFEX_ROOT=/path/to/prefix`
from `experiments/fex/build.sh`. Live execution needs both checked FEXCore
and Unicorn. A build without a usable ARM64 dispatcher can still prepare
images and run independent controls. Existing CMake caches retain their previous choices. To upgrade one, pass `-DPS5_FEXCORE=ON
-DPS5_FEX_CHECKED_IR=ON` and clear any stale prefix with `-DFEX_ROOT=`.

The Python package supplies the independent synthetic startup test. On Apple silicon, the Release setup above builds the [checked Unicorn backend](experiments/jit-lock/README.md) from the pinned archive. It trains the ARM64 adapter on four generated CPU controls during the first build. Supply `-DPS5_UNICORN_ARCHIVE=/absolute/path/to/unicorn-2.1.4.tar.gz` for an existing archive. A build that only has prebuilt Unicorn headers and a library keeps using that external dependency.

Automatic, scoped and staged launches all use native ARM64. A successful
launch logs `CPU_BACKEND native-arm64` followed by `ARM_COLD_OWNER admitted=1`
for first-touch compilation or `ARM_STATIC_OWNER admitted=1` for a generated
program. Unavailable or mismatched programs stop before guest execution.
Remove legacy CPU flags and environment overrides from launch scripts.
The `--native-arm64` flag remains valid for scoped sessions.

To disable automatic training use `-DPS5_CPU_AUTO_PGO=OFF`. To supply
an existing Unicorn library use `-DPS5_OPTIMIZED_UNICORN=OFF
-DUNICORN_ROOT=/path/to/prefix`. Check the selected library path in the
CMake output.

After configuration, the default test suite needs no network, game files or public captures. For an existing wheel installation set `-DUNICORN_ROOT=/path/to/site-packages/unicorn`. Use `-DPS5_CPU=OFF` for static inspection and GPU tests alone. A missing Unicorn package omits its tests. Check the configure output and CTest test list before interpreting a run.

For the accelerated startup decoder, supply a local copy of
[stb_vorbis.c at 21866938](https://raw.githubusercontent.com/nothings/stb/21866938dc8288aec83f31bb02e655a0d3847cd7/stb_vorbis.c)
with `-DPS5_STB_VORBIS_FILE=/absolute/path/to/stb_vorbis.c` at configure time.
CMake checks its SHA-256. Without it, the worker runs the original guest decoder.
The adapter decodes the checked stream into guest memory for startup only.
It does not enable playback. If FFmpeg is installed, CTest generates a stereo
tone to exercise the optional decoder.

See [5A and 5B evidence](docs/legacy/plan/ps5-macos-platform/STEP5AB.md) for the import correlations, remaining private blockers and generated CPU qualification. Run the serialized experiment without concurrent builds or tests.

## Step 6 Live UI

After the Release build, run the local app from its build tree. It uses the
CLI executables and generated fixtures in that tree. Keep them together.

```sh
open build/apps/macos/ps5_ui.app
# Optional display test with original samples only
build/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui --smoke
```

Automatic can start with an empty shader store. Install the
[shared compiler](docs/legacy/live-window.md#shared-shader-tools) in
`build/shader-tools` or configure `PS5_WINDOW_SHADER_TOOLS` in CMake.
The [picker](docs/legacy/live-window.md#automatic-picker) reuses verified
draws across launches and reports the missing tool when a draw needs it.

### Generated interactive desktop checks

On an active macOS 14 or newer desktop with Metal, use the Release build
above with testing enabled. Run this target alone, leave the display awake
and avoid switching Spaces or interacting with the probe windows.

```sh
cmake --build build --target generated_interactive_desktop
```

The target opens three fresh generated workers with the overlay off, on
and off. Each must confirm 120 presentations, movement, action and release.
The launcher smoke test then starts a child, stops it through the UI and
waits for cancellation before relaunching. Two stress runs each restart
12 times and verify input reset, delayed completion rejection and cleanup.
Only bounded probes float above ordinary windows to avoid losing display
ticks when covered. These checks are opt-in and run outside default CTest.

Check the printed reports for dropped frames, measured FPS and median, p95
and p99 frame times in milliseconds. The checks require valid measurements
without imposing a throughput threshold. A skipped display run leaves
verification incomplete. No image is needed. These generated measurements
provide no evidence of live guest presentation or gameplay.

### Offline capture replay

**Open Capture…** below the viewport loads a [PS5G capture](experiments/gpu/README.md#generated-submission-capture-and-offline-replay)
for offline replay. Use **Previous**, **Next** or the slider to select a frame.
The caption tracks the last confirmed display. The details panel shows the
queue, fence, submit and flip PCs, buffer addresses, texture version, shader
operation, gain and recorded synchronization events. A recorded discard
can still be viewed offline. Replaying a frame gives no live-game credit.

You can also open a [PS5S submission](experiments/gpu/README.md#graphics-submission-bridge)
to inspect the recorded source, command and shader buffers, and resources
before completion. For a rejected operation, the app shows the stage, word
offset, raw value and guest address when available.

The app validates the entire file before display. If opening a replacement
fails, the previous capture and frame remain available. Opening a capture
leaves the local startup source unchanged. Viewing works with CPU support
disabled. Recording requires a CPU-enabled test build.

To try the three-frame M fixture and test navigation in a visible window,
run the following from the repository root.

```sh
mkdir -p captures
run=$(mktemp -d captures/ui.XXXXXX)
build/experiments/gpu/gpu_record build/draw M "$run/m.ps5g" > "$run/m.rgba"
build/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui --smoke-replay "$run/m.ps5g"
```

The display check interrupts a pending load, reopens the window, visits
frames 1 → 2 → 3 → 2 → 1 and verifies that a rejected replacement leaves
frame 1 visible. The headless `macos.replay` test checks decoding and
diagnostics without a display.

### Inspect and launch

**Open** selects a local directory or image and runs read-only inspection.
The picker records the entry executable’s SHA-256 by default. If the loaded
bytes have changed, the worker stops before guest execution and the picker
asks you to open the source again.
Try `build/fixtures/A` and press **Check** to see the static launch blockers.
With the CPU and tests enabled, **Automatic** accepts a package or directory.
**Prepare** validates session startup without guest dispatch. **Launch** opens
the session window for display and input and runs until an unsupported
operation, fault, cancellation or budget stop. The staged diagnostics require
a supported package.
The worker checks CPU qualification on each attempt. A verified diagnostic
boundary does not mean a frame has been displayed.

For an extracted update, open the parent folder containing `<titleId>-app0/`
and `<titleId>-app0-patch0-union/`. The loader also recognizes `app0/` paired
with `patch0-union/` or `app0-patch0-union/`. It merges directories recursively
and reads each file from the patch when present, falling back to the base for
missing files such as `sce_sys/param.json`. Both folders stay unchanged.
A matching pair takes priority over loose files in the parent. Multiple pairs
or conflicting title IDs cause an error. Open the base folder directly to
use the original files.

For an earlier diagnostic stop, select **5C · First import**. Choose the first 5D
mode to return from `_init_env`, or **Register atexit** for the extended
preparation checks and the stop before `DT_INIT`. Choose **Execute DT_INIT** to run through
the constructor table or **Enter main** to reach game-intent initialization.
Choose **Initialize game intent** to run the offline model and stop before video output.
Choose **Open video output** to obtain a virtual port and stop at user service initialization.
This mode reports the handle in the launcher. It does not present a game frame.
Choose **Initialize user service** to validate priority 700 and continue to controller initialization.
Press **Launch** to opt into
the selected [bounded experiment](#steps-5c-and-5d-bounded-startup). The report counts
`atexit_returns` and `callbacks_returned` separately. Run it without concurrent
builds or tests. **Stop** interrupts the worker. Wait for it to exit before
starting again. When a stopped worker returns a report, the UI shows the stop
request alongside the final reason and source integrity result. Check lists up
to 12 additional blockers and counts any remaining ones.
Closing the window requests cancellation. Reopen it from the
Dock or with ⌘1 and use ⌘Q to quit. Keep reports local.

The startup menu follows the modes in the build. The text below the menu
explains the planned stop. Hover over **Prepare** or **Launch** to see the
corresponding CLI flag. The report keeps the operation and mode you used
even if you change the selection. It summarizes the furthest observed step,
including partial constructor progress and services in main when available.
An early stop can leave the selected boundary unreached.

The worker timer includes qualification. The final report shows guest timing,
stage, stop reason, execution and verification flags, PCs, call target and
dispatch count when available. Starting a source operation clears the sample
viewport. The current private startup path has no graphics submission.

The [generated video output demo](experiments/gpu/README.md#generated-video-output)
uses the same Metal viewport to display three guest-written frames from
two registered buffers. Run `build/experiments/gpu/gpu_video --present`
with CPU support and tests enabled.

**Draw** displays a labeled synthetic sample or a generated guest flip. The
display test waits for a visible window, checks both gains, resizes, interrupts
a pending draw by closing and reopening the window, draws
generated A and B when available, then repeats the first gain. A presentation
requires command completion and a positive drawable timestamp. Exit 77 means
the display or Metal device was unavailable. With `PS5_CPU=OFF`, inspection,
static checks and both synthetic gains remain available.

## Reproduce the experiments

For the optional static ARM64 build, see [how a selection becomes a signed worker](docs/architecture/STATIC_COMPILATION_ARCHITECTURE.md).

In a checked Release build, run `build/ps5_live "$SOURCE"` with a package
or extracted directory. Both inputs use the common session. Add `--auto OPTIONS`
to supply session options, or use `--prepare-session` to check startup without
executing the guest. Automatic launch keeps the expanded heap and allows up to
8 GiB of shared backing for direct mappings, committed PRT pages and shader
storage. Sparse views consume no backing. PRT undo stays capped at 256 MiB.
Use `--extended-mappings` to retain the 3 GiB cap or `--large-mappings` for the full
large profile. It looks for prepared shaders in
`optimized/` beside the build directory unless given `--shader-library DIR`.
To save or restore a checkpoint, use a matching static worker with
`--auto --native-checkpoint` and either `--checkpoint-load FILE` or
`--checkpoint-save NEW_FILE --checkpoint-after-calls COUNT`. Saving
continues the running session by default. The [offline replay tool](docs/architecture/STATIC_REFERENCE.md)
supplies a private diagnostic input and stops after a fresh headless save.
Legacy reference-engine archives are unsupported.

In the picker's Automatic window, the guest has fifteen minutes to complete
its first frame. Each completed surface flip starts a fresh six-minute
interval, even when the window is hidden. Close the window to end play.
For a fixed wall-clock limit, run
`build/ps5_live --window "$SOURCE" --auto --scoped-seconds 360`.
Headless, checkpoint and diagnostic runs keep their per-run deadlines.

`--execute-session` and its alias `--execute-scoped` retain their explicit
defaults. The session reports the first unsupported operation, including
the NID for an unresolved import. It verifies package integrity again after
teardown. Only explicit staged diagnostics such as `--execute-launch`
require the image that matches their recorded service sites.

Both launch modes validate the ELF entry and the CRT call to `DT_INIT`
against the loader plan. They share relocation, initial stack and main-thread
TLS setup. The scoped mode also supports indirect environment calls, eager
function slots, callback loads and a single main TLS template. The runtime
copies that template after relocation. Native startup requires one executable
with stateless dependencies and leaves initialization to the guest CRT.

The scoped runtime accepts named direct mappings through the virtual
reservation and physical ownership checks. C++ thread launch resolves a
guest vtable entry and uses the same scheduler as pthread creation. The
silent NGS2 service accepts up to eight outputs and advances playback by
one grain per call. Multi-output buffers must be readable and writable.

Both Metal paths share queue creation, vertex and index uploads, texture
uploads, the color encoder and resource bindings. The
indexed shader profiles and guest command checks remain restricted. On a
Metal Mac, compare a trusted prior implementation with the current one
using [the generated parity test](tests/gpu/compare_scoped_indexed.sh).
For a guest comparison, resume each build from the same compatible checkpoint
with the same stopping condition. Set `PS5_SCOPED_READBACK_DIR` to a fresh
directory per run, leave `PS5_SCOPED_READBACK_CHANGES` unset and run
`python3 tests/integration/compare_scoped_flips.py OLD_DIR NEW_DIR`.
This checks the complete sequence of saved RGB frames and requires at
least one nonuniform frame. Keep all checkpoints and readbacks private.

Use `build/ps5_live --window "$SOURCE" --execute-scoped` on a foreground
macOS desktop. The window snapshots each retired display surface before
guest reuse. Offscreen work and blank flips supply no image. Resizing
fits the guest aspect ratio above the controls. Closing cancels the session.
Omit `--window` for headless execution. The readback options work in both modes.
Only a positive Metal presentation timestamp produces `WINDOW first_presented=1`.

For an interactive check, build `window_lifecycle_test` explicitly and run
`build/window_lifecycle_test`. It requires a visible desktop and verifies
presentation before and after resize, close, and a second launch in the
same process. The default CTest suite stays headless.

Add [runtime validation](docs/legacy/scoped-runtime-validation.md) to inspect failed imports, provider errors and the preceding 256 call attempts.

* **Fixtures** — `ctest --test-dir build -R fixture_digests -V` rebuilds in a fresh directory, checks ELF properties with llvm-readobj and compares every generated payload and manifest by SHA-256. See `build/fixtures/hashes.json`.
* **Synthetic startup** — `ctest --test-dir build -R synthetic_startup -V` applies the C++ probe's segment plans and initial stack to fresh Unicorn instances in A → B → A order. A adds two integers. B uses a different load bias, a test wrapper, an initialized TLS word and a relocated pointer. INT3 marks a simulated import. B calls the resolved `fixture_error` export in `libfixture.so` and records the return value in the caller. The negative case replaces the export while leaving `service.bin` unchanged. Expected calls and register values are in [expected.json](tools/fixtures/expected.json). Test identifiers and the stack convention make no claim about the PS5 ABI.
* **CPU comparison** — See [CPU experiment](experiments/cpu/README.md) for the full measurements. CTest covers smoke checks, TLS base switching and timeout reporting.
* **Public graphics capture** — `cmake --build build --target gpu_capture` fetches and verifies the optional pinned public input. See [C1 evidence](experiments/gpu/README.md) for the register and shader checks.
* **Read-only startup inspection** — `build/ps5_startup build/fixtures/B` prints the inventory. To check the specific image from the plan, configure with `cmake -S . -B build -DPS5_PRIVATE_IMAGE="$SOURCE"` using its absolute path, then run `ctest --test-dir build -R private_inventory -V`. Clear the cached path with `cmake -S . -B build -UPS5_PRIVATE_IMAGE`. The opt-in check verifies the image digest before and after inspection. A passing regression means the expected inventory and blocker were observed.

## Steps 5C and 5D bounded startup

On macOS, `build/ps5_bounded "$SOURCE" --json` keeps the original read-only
baseline. It reports zero dispatches even when all imports are available.
The separate Release experiment requires a complete build with tests, the
native ARM64 runtime and the exact image in the plan. Keep its reports local.

For live rendering, `--execute-launch` defaults to real-time Metal. Both GPU protocols use the same native ARM64 dispatcher.
Prepare the [shader library](docs/legacy/plan/animal-well-mvp/EXECUTION.md#default-metal-launch-and-legacy-verification)
in `optimized/` beside the build directory or pass `--shader-library DIR`.
The realtime Metal worker shares validated shader modules, reuses admitted
frame metadata, packs vertex uploads and caches unchanged sampled data by
default. Eligible 4K flips use GPU tiling with a CPU fallback if setup fails.
Pass `--no-worker-optimizations` to compare against the previous realtime
worker. This keeps frame lag, asynchronous GPU splitting and the CPU backend
unchanged. Each `RT_FRAME` reports `worker_optimizations`.

For the original verification flow use `--legacy-gpu-support`.

Real-time Metal defaults to asynchronous fills and blits plus one frame of
CPU lead (`--experimental-frame-lag=1`, also spelled `--cross-frame`).
The guest can poll a virtual frame ticket before the GPU finishes. Access
to pending data still waits. Use `--experimental-frame-lag=0` after the
shader library arguments to wait for each frame while keeping asynchronous
work within a frame. Use `--sync-gpu` to disable both optimizations.

```sh
build/ps5_live "$SOURCE" --prepare-launch
build/ps5_live "$SOURCE" --execute-launch --legacy-gpu-support
build/ps5_live "$SOURCE" --prepare
build/ps5_live "$SOURCE" --execute
build/ps5_live "$SOURCE" --execute-init-env
build/ps5_live "$SOURCE" --prepare-atexit
build/ps5_live "$SOURCE" --execute-atexit
build/ps5_live "$SOURCE" --prepare-dt-init
build/ps5_live "$SOURCE" --execute-dt-init
build/ps5_live "$SOURCE" --prepare-main
build/ps5_live "$SOURCE" --execute-main
build/ps5_live "$SOURCE" --prepare-game-intent
build/ps5_live "$SOURCE" --execute-game-intent
build/ps5_live "$SOURCE" --prepare-video-out
build/ps5_live "$SOURCE" --execute-video-out
build/ps5_live "$SOURCE" --prepare-user-service
build/ps5_live "$SOURCE" --execute-user-service
```

Preparation checks the source digest, provider set, entry instructions, mappings,
relocation bytes, TLS and call traps without dispatch. All execution modes require
generated CPU qualification before starting the guest. Run each without concurrent
builds or tests. Ctrl-C cancels the attempt. Each guest execution slice has five seconds and at
most 16 dispatches for the early stops or 65,536 for constructor or main execution. Exit 0 requires successful preparation or the verified
boundary for the selected mode. Exit 1 indicates a failed check or earlier stop and 2 means
invalid arguments. Qualification goes to stderr and the local JSON report to
stdout. Neither CTest nor the static CLI starts the private guest.

A local Release launcher can reuse a successful CPU qualification for up to
24 hours. It checks the linked build ID and fingerprints the exact runner,
worker, controls, non-system libraries, test definitions, fixtures, tools and
host configuration. A change requires fresh qualification. The private receipt
in `build/.cpu-qualification/success` contains no guest inputs or timing samples.
A hit reports `qualification_cache` as `hit` on stderr. To measure CPU timing
afresh, run `python3 tests/cpu/serialized.py build`. Standalone diagnostics and
SSH benchmark packages always run the controls. Guest startup still runs from
the beginning on every launch.

The 5C mode `--execute` stops before the first service. The opt-in
[5D mode](docs/legacy/plan/ps5-macos-platform/STEP5D.md) `--execute-init-env`
checks the bundled libc definition, returns through the guest stack and stops at
the unresolved `atexit` call. Expect `init_env_returned` and `verified` to be
true with reason `unresolved_call`. No callback is registered or invoked.

Use `--prepare-atexit` for the extended read-only checks. The corresponding
`--execute-atexit` mode returns through both registrations and stops before the
entry stub invokes `DT_INIT`. Expect `before_dt_init`, two `atexit_returns`
and zero `callbacks_returned`. This counter records validated returns. A faulting
callback can change guest memory before returning. The session discards the
registrations on teardown.
Only generated programs exercise normal exit and callback execution.

Use `--prepare-dt-init` to validate the relocated tables without executing.
`--execute-dt-init` runs the entry stub through all 144 constructors and stops
on return to the caller. Expect `dt_init_returned` and `verified` to be true.
See the [5D notes](docs/legacy/plan/ps5-macos-platform/STEP5D.md) for supported services.

Use `--prepare-main` to verify the transfer from entry into main without dispatch.
`--execute-main` continues through two checked stack fills and stops on the
unresolved game-intent initialization call. Expect `main_entered` and
`verified` to be true and `main_services` to equal 2. This is early startup
inside main. The guest has yet to open video output.

Use `--prepare-game-intent` to check the additional binding without execution.
`--execute-game-intent` allows one session-local initialization and checks
the next unresolved call to `sceVideoOutOpen`. Expect `game_intent_returned`
and `verified` to be true, with three `main_services` returns. Verification
covers guest execution and the stop. The successful return is an offline
model with [documented evidence and limits](docs/legacy/plan/ps5-macos-platform/STEP5D.md#initialize-game-intent).

Use `--prepare-video-out` to check the video binding without guest execution.
`--execute-video-out` supports one virtual port per session for the observed
arguments (255, 0, 0, null). Expect `video_out_handle` equal to 1 and
`main_services` equal to 5. Verification includes the handle stored by the
guest and its subsequent unresolved call to `sceUserServiceInitialize`.

Use `--prepare-user-service` to verify the user-service binding without executing.
`--execute-user-service` accepts the observed four-byte priority of 700.
On return, expect `user_service_priority` equal to 700, six `main_services`
returns and a verified unresolved call to `scePadInit`. The offline service
does not sign in a user or change the host scheduling priority.

The next offline modes share one startup deadline and dispatch budget per run.
Use `build/ps5_live "$SOURCE" --execute-pad-open` to reach the virtual controller.
Replace `--execute-` with `--prepare-` for a read-only check of any row.

| Mode | Last modeled operation | Expected next call |
| --- | --- | --- |
| `--execute-pad-init` | Initialize the session controller service | `sceUserServiceGetInitialUser` |
| `--execute-initial-user` | Write offline user ID 1 | `scePadOpen` |
| `--execute-pad-open` | Open the standard virtual port for user 1 | `scePadGetControllerInformation` |
| `--execute-pad-info` | Write 28 bytes of controller capabilities | `memcpy` |
| `--execute-copy` | Copy 152 bytes of guest callbacks | `sceSysmoduleLoadModule` |
| `--execute-sysmodule` | Load the built-in silent NGS2 model | `sceNgs2SystemQueryBufferSize` |
| `--execute-ngs2-query` | Report the default modeled workspace size | `malloc` |
| `--execute-allocate` | Allocate guest memory for the workspace | `sceNgs2SystemCreate` |
| `--execute-ngs2-create` | Back the silent system with guest memory | `sceNgs2RackQueryBufferSize` |

The sampler mode `--execute-sampler` verifies the query and allocation in
fresh sessions before creating the sampler. The three sessions share one
qualification, deadline and total dispatch budget. The JSON fields
`verified_prefixes` and `prefix_dispatches` describe the earlier sessions.
Use `--prepare-sampler` to check the final profile without running it.
The subsequent `--execute-submixer` and `--execute-voices` groups each
verify three earlier checkpoints before the final run. They validate the
200-byte submixer configuration and five stereo voice setups. They do
not render samples or open audio hardware.

Further silent checkpoints cover reverb, voice commands, mastering and
routing. Use `--execute-outputs` to reach the thread attribute call.
`--execute-threads` checks a 256 KiB stack request and the guest cleanup
after the single runnable slot is exhausted. No worker is started.
`--execute-records` checks the callback table and bounded save name copy.
`--execute-save-user` loads the offline dialog module and reads the initial
user again. `--execute-dialogs` initializes the three session-local services
and stops before a read-only mount. Each group has a matching `--prepare-`
option. These checkpoints never access a host save directory.

Use `--execute-missing` to exercise the missing save path. The empty
namespace returns errors for read-only mount, stat and unmount. The
`--execute-universal` and `--execute-registration` groups set up one
local Universal Data System context and handle without network access.
`--execute-graphics` checks graphics data permissions in guest memory.
`--execute-agc` checks the version 13 initialization call and stops at
the register defaults request. Use `--execute-defaults` to follow the guest
through its public and internal tables. The version 13 model combines 700
measured register pairs with [one inferred reset](src/services/defaults.hpp).
The remaining 32 missing pairs still hit an unmapped guard page.
`--execute-driver` follows the unavailable registration path up to the
first request for direct graphics memory. `--execute-direct` verifies a
4 MiB allocation, its formatted label and the resulting non-executable
mapping. Graphics memory and allocation offsets belong to the session.
`--execute-buffers` checks both command records. `--execute-owner` and
`--execute-name-limit` follow the registration error path.
`--execute-sync-buffer` verifies a separate 64 KiB mapping and its first
guest write. `--execute-sync-registration` repeats the owner and name
checks and reaches the start of the first tiled surface calculation.

Use `--execute-surface-layout`, `--execute-surface-allocate` and
`--execute-surface-map` to inspect sizing, allocation and mapping of
the first 3840 × 2160 surface. It occupies 30 × 17 complete 64 KiB tiles.
`--execute-display-buffers` repeats the sequence for the second surface.
`--execute-display-attributes` follows the guest through the 80-byte
attribute setter and checks both 32-byte descriptors. The launcher also
offers `--execute-register-buffers`. It checks both backing allocations
against the open port and reports `video_buffers_registered` only after
publishing the pair in the current session.

Select `--execute-create-shader` to check the first shader's header and
code allocations and its relocated input table. `--execute-callback-table`
checks the subsequent callback registration and returns to the main
function. `--execute-frequency` verifies that the guest stores the
modeled 1,596,300,209 Hz counter rate before requesting system status.

Use `--execute-worker-group` to check all sixteen startup handoffs. Workers
pause after signaling their parent. `--execute-image-header` checks the
first in-memory image header. `--execute-image-inflate` compares the
guest's scanlines with zlib. `--execute-image-pixels` reapplies the PNG
filters to the decoded RGBA8 pixels and checks every row. The resource
profiles raise the single-context instruction quantum to 4,096 after
resource allocation and the pixel profile raises it to 16,384 after
pixel allocation. The five-second and 65,536-dispatch limits still apply.

Select `--execute-texture-upload` to follow the guest into the graphics
callback. It maps the texture, checks the 832-pixel pitch and compares
each uploaded row and its padding before the source pixels are freed.
The staged launch diagnostic checks the same rows while the allocation is live, then
allows the guest to free it and continue. Only the staged launch diagnostic can start a new
slice. Each verified texture release permits at most one renewal. After the first
release, the runtime waits until half the current dispatch or time budget is used
and a checked release or worker join returns to its caller. The session stays
live and discards unused time and dispatches on renewal. At most eight slices can run,
including the initial one. A timeout or failed check ends the attempt.
Reports include `execution_slices` and cumulative `dispatch_count` and can contain guest register
values. Keep them outside the repository. The staged launch diagnostic uses the existing
4,096-instruction quantum after UDS registration and 16,384 after the first
resource allocation when only one context is runnable. Diagnostic profiles keep their original schedules.

To exercise the AppKit controls with the same private image, run
`build/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui --smoke-launch "$SOURCE"`
in an active desktop session. This requests Stop before guest dispatch, waits for
cancellation, restarts and prints the second worker report. The probe can
succeed at a diagnostic service stop after a confirmed pixel release. Inspect
the worker JSON for the actual reason and verification status. A budget stop
still exits unsuccessfully.

These modes stop at a service boundary. They open no host audio device and
present no frames. See the [static inventory](tools/inventory.md) for a
reproducible list of the VideoOut profile's callable and deferred imports.

Generated tests exercise shared relocation and dispatch through dependency
constructors, TLS and entry. Run `ctest --test-dir build -R 'runtime[.](bounded|gate|startup|native|traps|live)' -V`.
The [5C notes](docs/legacy/plan/ps5-macos-platform/STEP5C.md) explain the narrower
native startup contract and the remaining service work.

## Static inspection and synthetic execution

Use the same commands with an application directory or a readable PFS image. The old `ps5_startup` probe remains available for the original root-level regression.

```sh
build/ps5run inspect build/fixtures/A --json
build/ps5run check build/fixtures/B --json
build/ps5run check "$SOURCE" --json > build/preflight.json
ctest --test-dir build -R 'content|loader_plan|runtime|gpu' -V
python3 tests/cpu/serialized.py build
```

`inspect` resolves metadata and the entry. `check` reports candidate paths, mappings, TLS, proposed initialization order, relocation writes and blockers. A zero exit means the report completed. Check the JSON status for launch readiness. Every check includes `backend_unqualified` because static inspection does not qualify or dispatch a CPU. Run the full optional appendix regression with `ctest --test-dir build -L private -V` after setting `PS5_PRIVATE_IMAGE`.

Each item in `bindings` describes one relocation. Its `target` is the absolute guest destination. If address addition overflows, `target` is null and `offset` preserves the original ELF offset. The signed `addend` applies to relative and absolute writes. `startup_writes` and `deferred_calls` contain zero-based indices into `bindings`. Non-null `required` and `selected` indices refer to `required_identities` and `selected_providers`. Index zero is valid. For unresolved imports, check `reason` and use `missing_evidence` to look up the missing fields in `evidence_sets`.

If the full report would exceed 16 MiB, `check` retries with shared diagnostics. When a binding has a `diagnostic` index, read `decision`, `required`, `selected` and `missing_evidence` from `diagnostics[index]`, including when the index is zero. Read the signed `addend` from the binding if present. Otherwise read it from that diagnostic. In compact reports, each required identity’s `evidence` indexes the `provenance` table, and `deferred_policy` applies to every index in `deferred_calls`. Full reports keep the evidence object on the identity and `policy` on each deferred binding. The compact format tries inline addends first, then shared addends if necessary. If neither fits, the command returns `report_limit`.

Use `loader::plan(entry, reader)` for ordinary ELF lookup. The legacy `plan(entry, reader, services)` signature is retained for source compatibility. Guest exports take precedence. If only a legacy address matches, the loader reports `legacy_provider_untyped` and leaves the write blocked. Even an untyped address can be an indirect call target.

Supply runtime providers through `loader::plan_typed(entry, reader, options)`. Each offer needs an ABI, a function or data kind, and a guest address below 2⁴⁷. A function address inside a mapped segment requires execute permission. An address outside existing mappings may designate a future runtime stub. The plan does not establish that the stub exists. Import constraints must identify a referenced undefined symbol by importing path, ELF symbol index and name. An untyped GOT reference may be an indirect call. Matching function and data offers are ambiguous until the import kind is specified. A lone runtime data offer also requires an explicit data import. Explicit versions come from these descriptors. ELF version tables remain unsupported.

Protected definitions bind locally for references from the defining image. Other images retain normal ELF search order. Hidden and internal definitions that require local relocation report `unsupported_local_definition`.

Static lookup alone cannot establish how guest code uses a pointer. The CPU-enabled `runtime.indirect` test runs generated GOT and absolute-pointer calls into non-executable data and checks the resulting fault address.

* **Content** supports unsigned D32 PFS direct and contiguous extents, stored and zlib PFSC blocks with an eight-block cache, and nested exFAT with contiguous and FAT-linked data. Paths are exact relative UTF-8 with ASCII case aliases rejected. Non-ASCII normalization and exFAT upcase table matching are outside this subset. Images are held in memory up to 256 MiB, logical volumes up to 4 GiB and individual reads up to 64 MiB. No mount or extraction is required.
* **Loader** plans unversioned x86-64 ELF relocations of types 1, 6, 7 and 8. A similar filename never grants a binding. Unsupported wrappers stay opaque. Initialization order is a plan only. Deferred calls have no executable thunks.
* **Session** runs one or more guest contexts in round-robin order on one Unicorn engine. It enforces a deadline and dispatch limit, rejects workloads requiring parallel execution, and accepts only registered single-byte INT3 sites with the expected resume PC. The tests compare independent raw and mapped A → B → A runs with a fresh engine per session. The one-page segments, service targets and two-instruction quantum belong to the test harness.
* **Service memory** uses `cpu::GuestMemory` while execution is paused. Reads and writes check the entire range against guest permissions before copying. Empty copies succeed. The read handler advances the session’s virtual file cursor only after a successful copy. Loader initialization and diagnostics retain privileged engine access.
* **Synthetic read** — `ctest --test-dir build -R runtime.read -V` runs [C](tools/fixtures/C.S) from a directory and a nested image. Two serialized contexts call `fixture_read` through a relocated GOT slot. The test ABI passes a virtual handle in RDI, destination in R11 and length in RAX. The INT3 stub moves the result from R11 to RAX and executes RET. The caller checks its stack, exact bytes, short read, EOF, invalid handle (−9) and failed copy (−14). Restart rejects the cancelled session’s handles. Only the test harness registers this stub and preopens `input.bin`. PS5 service compatibility remains unverified.
* **Graphics** verifies the C1 structure separately from the synthetic draw. The [offscreen Metal test](experiments/gpu/README.md#synthetic-fragment-test) translates one literal move into an RGB multiplier and checks two blended frames, clear colors and fence order. The [generated guest demo](experiments/gpu/README.md#generated-guest-frames) checks two guest submissions and optionally presents both frames with `build/experiments/gpu/gpu_frames build/draw --present`. The [multiframe demo](experiments/gpu/README.md#multiple-frames-in-one-synthetic-session) runs three draws in one generated guest with texture reuse and RGB operations. The [backend comparison](experiments/gpu/compare/README.md) retains direct Metal for the current synthetic workload. Full shader translation and live graphics remain open.

See the [integration evidence](docs/legacy/plan/ps5-macos-platform/STEP2.md) for results and remaining blockers.

[Experiment results](docs/legacy/plan/ps5-macos-platform/result.schema.json) distinguish an observed failure from a blocked test. Keep build products, local reports and captures out of Git and published artifacts.

## Step 1 decision on this Mac

The clean Release suite passed ten default checks and the optional image regression. The [full CPU experiment](experiments/cpu/README.md) goes beyond those checks. The run with the revised TLS probe reproduced the failures.

| Candidate | Worst batch p95 in the integrated run | Decision |
| --- | ---: | --- |
| Unicorn 2.1.4 on arm64 | 1.734 ms | Keep for single-thread diagnostics. Two engines sharing memory lost locked increments. |
| Rosetta mapped worker | 0.169 ms | Synthetic only. The FS-base probe raised SIGILL, the requested JIT address differed, and host access remains unrestricted. |

Both workers completed 20 cold launches and 100 cancellations within the cancellation budget. Neither qualifies for real input. Evaluate a CPU backend with coherent shared atomics before attempting live startup. These timings cover the fixed synthetic tick only.

A → B → A reached service exits with EAX values 42, 13 and 42. B's stub returned −22. The public C1 check verified 18 packets and rejected both missing state and truncation. The read-only private check found the five expected loadable segments and 17 direct dependencies. The first unresolved root-level name was `libSceAgcDriver.prx`. No private code ran. No frame was rendered.

## macOS CI downloads

The **macOS checks** workflow produces two Apple Silicon developer ZIPs.
Use macOS 26 with Rosetta and Xcode 26.5 for the startup controls. These
builds use ad hoc signing and are not notarized. Extract the full folder
to a writable location. No private applications or shader libraries are included.

* **ps5-cli-macos-arm64.zip** includes `ps5run`, `ps5_live` and their controls.
  From the extracted folder run `./ps5run inspect fixtures/A --json`.
* **ps5-gui-macos-arm64.zip** contains `ps5_ui.app` and its adjacent `runner`
  directory. Keep both together. The GUI needs a Metal-capable desktop.

Benchmark starts after Build. Test waits for the test archive and uses
the normal build tree. Benchmark exercises the packaged CLI on a generated guest
and reports [elapsed time before GPU dispatch](docs/legacy/session-bench.md#first-submission-diagnostic-without-rendering).

Build reuses the test bundle and both ZIPs when the hosted image, tool paths,
workspace and tracked build inputs match. Only this README and the docs
directory are excluded from the input fingerprint. Changes to code, build
recipes or workflows trigger a rebuild with the compiler and dependency
caches. Test and Benchmark run again on every workflow run.

Test runs the full selection in one macos-26 job with one CTest worker.
The job downloads the archive once and shares CPU qualification across
live sessions. Benchmark runs independently.
