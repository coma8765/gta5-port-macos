# SSH frame benchmark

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
  Requests sharing the directory use the same lock. A running ps5_live
  outside that directory is also checked before starting a measurement.

## Compare native CPU features

On a prepared host, install a matching portable build and run three modes
serially with the same executable, image and shader index.

```sh
python3 tools/ssh_bench.py user@mac --prepare build-ssh --backend features --frames 1803
```

| Mode | CPU option | Verification |
|---|---|---|
| `unbatched` | `--unset-experimental-arm64-batching` | No batch, block or Rosetta counters |
| `batched` | Default | ARM64 counters present, no block counters |
| `blocks` | `--experimental-native-blocks` | ARM64 and block counters present |

Select a single row with `--backend MODE`. The unbatched control retains
Unicorn's small batches. A counter of zero means the path did no work.
The original `native` option still runs the installed default, which may
predate ARM64 batching. The `both` option still compares native and Rosetta.
Use separate builds to compare compiler profiles. Runtime switches cannot
disable compiler optimizations.

CPU time uses the engine's `unicorn_us` interval and includes native work.
GPU time uses `gpu_us`. The console and results report per-frame means and
nearest-rank p95 in milliseconds. Compare the same frame window and check
the CPU, image and shader hashes before comparing two archived reports.

## Prepare a new server

Use a trusted private Mac on AC power with low power mode disabled, enough
free disk space, compatible macOS and Metal, Xcode command-line tools,
`/usr/bin/python3` (3.9+), and Rosetta 2 for the translated helper.
Keep other CPU and GPU workloads off the server during measurement.

Build locally with the [project prerequisites](../README.md#build-and-test)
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
The deadline uses the gap between consecutive checked returns including pauses.
FPS is the number of measured intervals divided by their elapsed wall time.
The post-menu window starts at 965 when available. GPU execution overlaps
host wait. Do not add their timings. This is an offscreen 4K opening and loading
benchmark with silent audio and a scripted menu press. It cannot establish
interactive gameplay or presentation performance.

Run the local unit tests with `python3 -B -m unittest tools.test_ssh_bench`.
