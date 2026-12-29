# SSH frame benchmark

> **Archived instructions**
> Current SSH bundles run the native ARM64 dispatcher and require checked FEXCore with replay disabled. The CPU comparisons below describe older bundles. See `python3 tools/ssh_bench.py --help` for supported arguments. See the [current launcher instructions](../../README.md#reproduce-the-experiments).

Run the native Unicorn and Rosetta helper configurations on the same Apple silicon
Mac. The client transfers the benchmark script on each invocation. The server
keeps the Release binaries, game image, shader library and results between runs.
The client does no per-frame work. An SSH disconnect leaves the worker running.

## Run on a prepared Mac

```sh
python3 tools/ssh_bench.py user@mac --runs 2 --within-ms 33 --capture-unique
```

The destination can also be an SSH config alias. Use `--port 2222` for a custom port.
The host key must already be trusted and non-interactive SSH must work.
The default directory is `~/awbench` on the server. Use `--root NAME` for a
different private directory under the remote account's home.

- `--backend both` runs native and Rosetta serially. `--runs N` repeats each
  backend N times and reverses the order every other repetition. Use
  `--backend native` or `--backend rosetta` for a single configuration.
- `--frames N` defaults to the verified 1,803-frame limit. `--warmup N`
  excludes the first N returns (default 30, minimum 1). For a shorter smoke
  run use `--frames 150`. Each invocation includes full CPU qualification.
- `--within-ms N` counts intervals at or below N milliseconds (default 33).
  It does not change playback speed or stop the run on a missed deadline.
- `--capture-unique` writes PNGs under each run's `unique/` after timing.
  It deduplicates full RGBA bytes by SHA-256 across the existing checkpoint
  samples and changed nonblack gameplay readbacks. The first sequence names
  each PNG. The script does not capture every intermediate frame or hash
  additional images during rendering.
- `--detach` prints the remote path and returns after spawning the worker.
  Read `status` and `bench.log` there for completion. Foreground mode waits
  and propagates failure. A competing invocation prints BUSY and exits 75.
  SSH and local FEX benchmarks share an exclusive per-user host lock across
  worktrees and remote roots. The lock survives detached launches. A running ps5_live
  outside that directory is also checked before starting a measurement.
  During a run, five-second load samples count other `ps5_live` processes.
  A nonzero `peak_other_runners` in the result triggers a concurrency warning.
  Keep those timings separate from isolated results. All frames still count.
  Short overlaps between samples and other GPU workloads can go undetected.

## Compare native CPU features

On a prepared host, install a matching portable build and run three modes
serially with the same executable, image and shader index.

```sh
python3 tools/ssh_bench.py user@mac --prepare build-ssh --backend features --frames 1803
```

| Mode | CPU option | Verification |
|---|---|---|
| `unbatched` | `--unset-experimental-arm64-batching` | No batch, block or Rosetta counters |
| `batched` | `--experimental-arm64-batching` | ARM64 counters present, no block counters |
| `blocks` | `--experimental-native-blocks` | ARM64 and block counters present |

Select a single row with `--backend MODE`. The unbatched control retains
Unicorn's small batches. A counter of zero means the path did no work.
The SSH runner sets `PS5_FEX_AUTO=0` to preserve its Unicorn comparison.
With `native`, current real-time builds
use the same CPU paths as `blocks`. Older builds may predate batching. The `both` option still compares native and Rosetta.
Use separate builds to compare compiler profiles. Runtime switches cannot
disable compiler optimizations.

CPU time uses the engine's `unicorn_us` interval and includes native work.
GPU time uses `gpu_us`. The console and results report per-frame means and
nearest-rank p95 in milliseconds. Compare the same frame window and check
the CPU, image and shader hashes before comparing two archived reports.

## Custom runtime and build options

Pass extra realtime options to every run with `--custom-args`. The benchmark
manages the backend, frame count, shader library, headless audio and output
paths. Select CPU modes with `--backend` and the frame limit with `--frames`.

```sh
python3 tools/ssh_bench.py user@mac --backend features --custom-args="--compact-readbacks"
```

With `--prepare BUILD`, add `--custom-build-args` to configure and build
`ps5_live` locally before upload. Put CMake configure options first, then
an optional standalone `--` and options for `cmake --build`. This example
reuses a build directory with dependencies configured as described below.

```sh
python3 tools/ssh_bench.py user@mac --prepare build-ssh --backend native \
  --custom-build-args="-DPS5_CPU_PROFILE_USE= -- --parallel 4" \
  --custom-args="--compact-readbacks"
```

Both options use shell-style quoting to split arguments without evaluating
shell commands. Quote paths containing spaces inside the argument string.
Runtime options appear in remote logs. Build options stay local. Omit
`--custom-build-args` to reuse an existing executable without rebuilding.

## Compare asynchronous and synchronous Metal execution

Prepare a current build before testing beyond the menu. Run these serially
with the same executable and CPU selection.

```sh
python3 tools/ssh_bench.py user@mac --backend native --custom-args="--experimental-frame-lag=0"
python3 tools/ssh_bench.py user@mac --backend native --custom-args="--sync-gpu"
```

On eligible frames, the default submits the initial compute and blit work
before CPU draw preparation. A second command buffer on the same Metal queue
contains the remaining work and readback. Frames without an initial fill group
follow the original path. With zero frame lag the guest waits for both buffers.

In each RT_FRAME record, `gpu_split` indicates an early submission.
`prefix_encode_us` measures the time between commits and `gpu_overlap_us`
estimates the portion spent executing the first buffer during host encoding.
These intervals overlap `encode_us`. GPU time counts the union of both GPU
execution intervals and `wait_us` starts at the final commit. Compare total
frame times to account for the cost of splitting command buffers.

### Realtime worker comparison

Run the same Release binary, index and frame window twice. Compare
`RT_FRAME.worker_optimizations` and check for concurrent runners.

```sh
python3 tools/ssh_bench.py user@mac --backend native --frames 1803 --custom-args="--no-worker-optimizations"
python3 tools/ssh_bench.py user@mac --backend native --frames 1803
```

Both settings keep the same guest CPU, verification checks and GPU scheduling.
Shared draws retain the registered entry and vertex range. Cached texture
uploads require identical bytes. Deferred work owns its decoded frame through
retirement. The standard shader index accepts 128 source packs and 1,024
keys. Existing private experiments with `PS5_RT_RENDER_16MS=1` and
`PS5_RT_EXTENDED_INDEX=1` can use 512 source packs and 4,096 keys in
either mode. Shader variants are outside this comparison.

### Cross-frame execution

The default is `--experimental-frame-lag=1`. Compare it with zero lag
using the same executable, CPU backend and frame count.

```sh
python3 tools/ssh_bench.py user@mac --backend native --frames 1803
python3 tools/ssh_bench.py user@mac --backend native --frames 1803 --custom-args="--experimental-frame-lag=0"
```

Both runs enable asynchronous fills and blits. The older `--cross-frame`
flag selects lag 1. `--sync-gpu` selects lag 0 and disables the split.
Explicit lag 1 conflicts with `--sync-gpu`. Duplicate lag settings are rejected.

The worker renders an immutable snapshot. At submission N the previous
submission has retired, with an empty slot at startup. The live queue fences all
guest destinations, including the terminal release counter. A poll joins
the renderer before observing the counter. The engine owner validates
completion and publishes resources before labels. A failed renderer
cannot advance the slot or expose a speculative release value.

Reads of pending GPU output, host copies, overlapping stores,
permission changes, the next submission and shutdown wait for completion.
The menu decision, interactive stepping after the menu and the final frame
also wait. Real readbacks and observations keep their original sequence
numbers. No placeholder pixels enter the image checks.

`cross_frame_count` counts guest returns before the guest thread started
waiting for the previous submission (`join_ns`). A return can precede the
first Metal commit. To measure the time the GPU was in flight during the
next guest slice, the scorer reports `cross_frame_in_flight`. It intersects
`[guest_ret_ns, join_ns]` with `[gpu_commit_ns, gpu_complete_ns]`. This
wall time can include idle gaps. `unicorn_us` includes waits triggered
inside emulated memory accesses.

In a paired 1,803-frame M1 Pro run of the 4K opening and scripted menu
sequence, both modes used the same unprofiled Release build. After 30 warmup
frames, lag 1 averaged 23.71 FPS versus 18.25 FPS for lag 0. Frame p95 fell
from 65.86 to 51.82 ms. The mean overlap window was 12.83 ms. The four
checkpoint hashes and per-frame nonblack pixel counts matched. This single
comparison does not measure input latency or guarantee gains in other scenes.

For runs beyond frame 963 the tool supplies `--benchmark-advance`. After
the verified menu press, subsequent changes advance with neutral input
without waiting for an interactive decision or writing every changed frame.
With `--capture-unique`, it uses `--benchmark-record` instead to retain the
changed frames. Allow extra disk space and compare like recording modes.
Without either option the interactive launcher still waits for decisions.

The live input gate and benchmark require one complete pair of known intro
and menu hashes. On the M1 Pro the intro and menu differed from the original
references by one level in 61 and 73 RGB channels respectively. The check
accepts the exact second pair without permitting arbitrary pixel differences.
The output JSON includes the sample hashes and number of split frames.

## Prepare a new server

Use a trusted private Mac on AC power with low power mode disabled, enough
free disk space, compatible macOS and Metal, Xcode command-line tools,
`/usr/bin/python3` (3.9+), and Rosetta 2 for the translated helper.
Keep other CPU and GPU workloads off the server during measurement.

Build locally with the [project prerequisites](../../README.md#build-and-test)
and the same dependencies used for the live workload, including the reviewed
private collector and the matching Unicorn build. Use a dedicated, clean build
directory. The opt-in portable launcher expects its tests beside the executable.

```sh
cmake -S . -B build-ssh -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=ON \
  -DPS5_SSH_BENCH=ON -DUNICORN_ROOT="$UNICORN_ROOT" \
  -DPS5_STB_VORBIS_FILE="$STB_VORBIS" -DPS5_PRIVATE_SMEM_COLLECTOR="$COLLECTOR"
cmake --build build-ssh --target ps5_live --parallel 4
python3 tools/ssh_bench.py user@mac --prepare build-ssh \
  --image "$IMAGE" --shaders "$SHADER_LIBRARY" --prepare-only
```

Only transfer data and tools you have permission to use on that host.
The installation includes the runner, helper, matching qualification programs,
generated fixtures, Python controls, CTest and the Darwin NDK linker with
its supporting libraries. Check that these tools are compatible with the
remote host. The shader library needs a version 2 index with locally accessible
frame directories. The installer copies the required captures and shader
artifacts and rewrites the remote index. It does not install system packages.

An existing `input.ffpfsc` or `shaders/` is never replaced. Omit these arguments
when reusing them. To refresh just the executable bundle, repeat
`--prepare build-ssh --prepare-only`. This creates a versioned release and
switches the benchmark-specific `ssh-current` symlink. The original standalone
installation remains available. Without a symlink, the script uses the original
runner directly in the remote root. Keep `bin`, the controls and the shader index
together. No old results, inputs or releases are automatically deleted.

## Interpret a run

Each request creates a private `runs/<id>/` with its own script, arguments, log,
status and `results.json`. Each backend has a subdirectory with the exact command,
power and thermal information, sampled process load, stdout, stderr, the original
observations, reference samples and `summary.json`. The reports include the
runner and input hashes and Rosetta helper counters. Inspect the counters to see
how much work the helper performed. Metal and the main process remain native.

The scorer requires consecutive fresh GPU completions, monotonic checked guest
returns, an unchanged image, the expected stop and matching checkpoint hashes.
The deadline uses consecutive completion times including pauses. Each frame
completes at the later of its checked guest return and its retirement.
FPS is the number of measured intervals divided by their elapsed wall time.
The post-menu window starts at 965 when available. GPU execution overlaps
host wait. Do not add their timings. This is an offscreen 4K opening and loading
benchmark with silent audio and a scripted menu press. It cannot establish
interactive gameplay or presentation performance.

Run the local unit tests with `python3 -B -m unittest tools.test_ssh_bench`.
