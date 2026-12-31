# Runtime integration on Apple silicon

> **Historical integration notes.** Standalone FEXCore and Unicorn execution
> is deprecated. See [runtime architecture](../architecture/README.md) for
> their remaining roles, [testing](../testing/README.md) for static ARM64
> checks and [the picker](../user_interface/README.md#start-the-static-picker)
> for the unified Automatic launch path.

Start with a clean FEX prefix. Follow [FEXCore setup](fexcore.md) to build the pinned dependency with this checkout's patches. Point a Release build at that prefix and a compatible Unicorn installation. Enable BUILD_TESTING, PS5_FEXCORE and PS5_FEX_CHECKED_IR. Use a host with Metal and permission to run signed JIT binaries. Keep old prefixes for comparisons.

## Unified window timing

With `--window IMAGE --execute-session`, FPS counts frames macOS reports as
presented. Guest CPU shows elapsed time inside guest engine calls, including
worker handoffs. Runtime shows the rest of the non-graphics interval, including
service handling and scheduler waits. Both counters reset at each window flip.
The first interval includes guest startup. Graphics submissions, shader waits
during submission, readback and presentation are excluded from these counters.

GPU shows Metal command-buffer execution time for automatic draws. A dash
means that the flip supplied no GPU timestamp, including indexed and CPU-only
paths. Shader stalls count blocking waits and synchronous deferred shader loads.
The HUD shows their cumulative duration. These figures do not sum to frame time.

## Generated tests

```sh
cmake --build build --parallel 6 --target ps5_live ps5_inventory_probe scoped_validation_fixture \
  fex_unmap_test fex_memory_test fex_vectors_test scoped_recycle_test scoped_workers_test \
  startup_isa_test archive_stream_bench gpu_scoped_procedural_test gpu_procedural_test gpu_procedural_metal_test
ctest --test-dir build --output-on-failure -R '^(cpu_control|cpu[.]((continuous_)?fex_(unmap|memory|vectors)|continuous_fex_vector_memory|startup_(vectors|atomics))|runtime[.]scoped_(workers|recycle_.*|archive|fex|validation_live)|content[.]archive_stream|gpu[.](procedural|metal.procedural|scoped.procedural))$'
```

Check for missing or skipped cases. The main checks are

- [Memory](fex-memory.md) covers sparse backing, data holes, resetting mappings, cached translation invalidation, pending GPU writes and budget rejection.
- [Scheduling](scoped-checkpoints.md) covers 160 lifetimes on 64 slots. A generated guest also creates and joins 130 workers. The test compares worker identities and progress across automatic and explicit ARM64 launches.
- The [CPU cases](fexcore.md) exercise representative vector and atomic encodings. Native counts include the harness. Guest contexts run cooperatively.
- Four readers use the content API over generated sparse files. An independent file reader checks each returned block. For private split installs, run `build/archive_stream_bench "$GAME"`. The two passes share an uncontrolled OS cache. This measures host archive access. To check whether the guest has read anything, use the [first-read test](scoped-first-read.md).
- The GPU tests exercise command projection, shader decoding, invalid operands and rendered Metal output on generated fixtures. They establish no coverage percentage for a private shader library.

## Compare two builds using private inputs

Provide a flat Animal Well input, a merged The Pathless install, a local matching shader library and its trusted exporter. Use a fresh private output directory outside the source tree. Never commit checkpoints, logs or frame samples.

```sh
python3 -B tools/compatibility_pair.py --baseline "$BASE" --candidate "$BUILD" \
  --animal "$AW" --pathless "$TP" --library "$LIB" --exporter "$EXPORTER" --output "$PRIVATE_OUT"
```

Both builds must contain `ps5_inventory_probe` and `ps5_live`. For each build, the tool checks ARM64 admission as soon as The Pathless reaches its first submission. Both startup inventories and the submission reports must agree before either Animal Well capture starts.

The candidate must report `CPU_BACKEND native-arm64` and one admitted ARM64 owner. To use the older baseline at `9deb03ff`, configure that checkout with `PS5_ARM_STATIC_LAUNCH=ON` and keep its source tree available. The tool runs each build's own `tools/arm_prebuild.py` for static launches. Only a generated baseline worker may report `CPU_BACKEND fexcore`. Its final engine must report `ARM_STATIC_OWNER admitted=1` and positive `ARM_OWNER` runs and `ARM_NATIVE` execution counters at The Pathless submission zero and Animal Well frame 1,940.

Animal Well runs with native ARM64 and Metal for 1,940 frames. The comparison uses the stable frame fields defined in `tools/fex_bench.py` and SHA-256 hashes of the saved RGBA samples. It excludes elapsed times and checks that the last 120 frames have nonblack pixels. These bounded checks do not cover full gameplay.

## Check menu restarts on the common session path

Use an isolated Apple silicon Release build with checked FEX, a prepared
shader library shared by both runs and two trusted generated programs. The dispatcher checks immutable text before using either
program. Leave the CPU selector automatic. Run the generated controls first
in a separate test build, since live controls populate the qualification cache.

```sh
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=ON \
  -DUNICORN_ROOT="$UNICORN_ROOT" -DFEX_ROOT="$FEX_ROOT" -DPS5_FEXCORE=ON \
  -DPS5_FEX_CHECKED_IR=ON -DPS5_ARM_NATIVE_HEADER= \
  "-DPS5_ARM_NATIVE_HEADERS=$FIRST_HEADER;$SECOND_HEADER"
cmake --build "$BUILD" --parallel 2 --target ps5_live scoped_validation_fixture
python3 -B tools/session_matrix.py --build "$BUILD" --shader-library "$LIB" --output "$NEW_PRIVATE_DIRECTORY" \
  --animal "$AW" --animal-reference "$AW_REVIEWED" --animal-flips "$AW_FLIPS" \
  --pathless "$TP" --pathless-reference "$TP_REVIEWED" --pathless-flips "$TP_FLIPS"
```

The matrix allows 1,800 seconds per session by default. Use
`--session-seconds 5400` for longer menu probes. The matrix accepts 1 to
5,400 seconds and passes that value unchanged to `--scoped-seconds`.
The outer process timeout adds 300 seconds for startup, reporting and
teardown. A report can arrive before the process exits. An outer timeout,
a nonzero exit or a failed report still fails the session.
Direct launches retain the 360-second default.
Only an explicit `--menu-probe-flips` raises the `--scoped-seconds` ceiling
from 1,800 to 5,400 seconds. Dispatch limits and cancellation still apply.

For an extended shader library, add `--shader-exporter "$EXPORTER"` with
the [trusted local exporter](live-window.md). All six sessions use the same
exporter. Each gets a fresh `shader-requests` path inside its private output
directory, created by the renderer on first use. Keep these files local.

To enable the [independent indexed compiler](../../tools/anyps5/README.md#independent-indexed-draws),
append all three flags to the matrix command with trusted absolute executable paths.

```sh
  --indexed-first-draw "$PS5_INDEXED_FIRST_DRAW" \
  --indexed-spirv-val "$PS5_INDEXED_SPIRV_VAL" \
  --indexed-translate-stage "$PS5_INDEXED_TRANSLATE_STAGE"
```

The shell expands the values above. The matrix strips inherited `PS5_*` and
`DYLD_*` settings, so exporting variables alone leaves the compiler disabled.
It checks and resolves the three paths before launch and uses the same paths
for all six sessions. The build supplies Python and `indexed_pack.py`.

Each flip argument is a comma-separated triple of increasing retired surface
IDs. Supply independently reviewed P6 files named `menu.ppm`, `navigation.ppm`
and `confirmation.ppm` in each private reference directory. Select a visible
menu, the changed selection after Down and the resulting screen after Cross.
Keep the files, logs and captures local. A mismatch needs review. Never
regenerate references from the run under test.

Review the full resolution images alongside the input log. A loading symbol
can make a black image nonuniform, and background animation can produce three
distinct files without any response to input. Check the selection marker on
both rows and identify the new screen after confirmation. Compare with a
neutral run at the same retired surface IDs when animation obscures the change.
A returned highlight or an input receipt alone does not prove confirmation.
Check repeatability at the selected IDs before relying on the images. If the
same selection animates differently on repeat, record the mismatch and review
the timing. Keep the exact full-image comparison. Checkpoint-local indexed
counts need independent alignment to the session’s retired surface IDs.

Each launch uses a new process with `--execute-session --menu-probe-flips A,B,C`.
The probe starts neutral. After each of the first two captures the next two
successful guest pad reads deliver the press and release. The private probe
report keeps `menu_deliveries` and records each successful transition in
`menu_events` with its `event`, `button` and most recently retired `surface` ID.
The matrix requires both Down events in `[A, B)` and both Cross events in
`[B, C)`, with each press followed by its release on the same or a later
surface. These IDs locate the reads in the session. They cannot establish
which draw, if any, used the input.

Missing reads, skipped surfaces and specialized renderer attempts stop the
probe. Indexed commands are eligible after shader and binding validation. The
probe checks the selected renderer before its first append and counts shared
flips after retirement.
The driver requires every indexed flip to be accounted for. Each Animal Well
launch must retire an ordered automatic flip. Each launch of The Pathless
must retire a shared indexed Metal flip. The driver reports chain submissions
and flips independently. Neither can satisfy these route checks.

The probe checks the selected offscreen provider before append.
`shared_feedback_draws` counts completed Metal feedback passes even if later
work fails. The driver requires one completion per feedback dispatch and rejects
a nonzero `cpu_feedback_draws` count. Offscreen passes cannot satisfy the flip check.

The driver compares the three images exactly and requires generated ARM64 blocks and charges
from the live engine. It reports checked FEX retirement separately. Normal
window input and explicit checkpoint replay do not use this probe.

The driver runs Animal Well → The Pathless → Animal Well twice. It preserves
the first two fresh CPU qualification directories under the build and requires
three cache hits after the third fresh launch. This covers CPU qualification
and process restart only. Shader cache reuse, same-host relaunch and visible
presentation need separate evidence. Current shared rendering coverage is
incomplete, so this is a failing gate until both guests reach the reviewed
screens without specialization.

`runtime.session_matrix` checks the driver with synthetic reports and pixels.
`runtime.session_graphics` launches a separate generated ELF with an extra
data segment. It registers compute and pixel programs and verifies their
relocated addresses through a release packet. It does not execute a draw.

### Guest timing with drawing disabled

Run `python3 tools/skip_draw.py BUILD/ps5_live IMAGE --flips 181` on a trusted
machine with the private image. The diagnostic uses `--execute-session
--skip-draw-flips N` (2–10000). It preserves automatic frame input validation,
completion labels and flip notifications. It omits draw execution, render target
writes, readback and presentation. Indexed, initial and chained graphics paths
stop the run. A guest that reads graphics results may behave differently.
This mode cannot be used with a window, shaders, captures, menu probes or
checkpoints.

The first flip establishes the baseline. Each remaining row of `flips.csv`
contains the ending flip number, elapsed time inside guest engine runs and
total elapsed time since the previous flip in milliseconds. Scheduling can
affect both. These measurements do not establish rendered FPS or gameplay
correctness. Keep the image, generated programs and raw logs out of PR jobs.
