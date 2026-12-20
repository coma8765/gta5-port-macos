# Native ARM64 batching and caching

The live launcher enables native ARM64 loop batching by default. Real-time
launches also enable the extended paths described below. Use
`--experimental-arm64-batching` for the two byte loops alone. Set at most
one CPU selector immediately after `--execute-launch`. Preparation modes do not
enable batching. The low-level engine API still requires explicit activation.

```sh
BUILD/ps5_live "$IMAGE" --execute-launch --experimental-arm64-batching \
  --experimental-realtime "$LIBRARY" --headless-audio \
  --realtime-frames 963 --realtime-samples "$NEW_DIRECTORY"
```

Use `--unset-experimental-arm64-batching` for the original Unicorn control. The ARM64 option is mutually exclusive with `--experimental-rosetta`. Both use the same preflight, 4 KiB windows, engine-local 32-entry cache, operand equality checks, guest scheduling boundaries and commit rules. The ARM64 path computes the results from checked snapshots in the parent process. It creates no helper, socket or guest executable mapping. The Release object contains vectorized 16-byte complement and comparison instructions. Unicorn executes all other guest code. Metal stays on the host.

## Offscreen measurements

Both modes run on Apple Silicon. The control already uses Unicorn’s small loop batches. The flag adds native execution and result reuse for two x86-64 instruction patterns. One copies bytes with every bit inverted. The other updates differing bytes and records whether it wrote anything. Neither check depends on a title identifier or a fixed guest address.

These measurements used the experimental Release build before integration with the current launcher. All six runs used the same binary and shader index, headless audio and 963 consecutive Metal frames through the first visible menu. The retained order was ARM64 then Unicorn in each pair. Two additional Unicorn runs were excluded for overlapping processes or GPU work. Sampling Metal client activity once per second showed no competing game or probe submissions in the measured windows. macOS desktop activity and background CPU work continued. Another launcher started near the end of the final control, with no observed Metal submissions during that run. The CPU outlier was already present through frame 800 (77.76 ms p95).

| Pair | Unicorn FPS | ARM64 FPS | Unicorn p95 CPU ms | ARM64 p95 CPU ms | Unicorn mean GPU ms | ARM64 mean GPU ms |
|---|---:|---:|---:|---:|---:|---:|
| 1 | 9.31 | 8.96 | 49.13 | 47.77 | 26.36 | 31.13 |
| 2 | 8.70 | 8.94 | 49.01 | 47.69 | 33.80 | 32.11 |
| 3 | 8.42 | 8.28 | 76.38 | 49.26 | 25.82 | 39.77 |
| Median | 8.70 | 8.94 | 49.13 | 47.77 | 26.36 | 32.11 |

Frames 31–963 give 933 timed frames per run. FPS uses elapsed time from the first timed resume to the last guest return. CPU p95 uses the nearest rank of engine times (`unicorn_us`), including batch handling. The last row takes each column’s median across runs. Median p95 CPU changed by -2.8% and median FPS by +2.7%. ARM64 led on CPU p95 in three pairs and on FPS in one. GPU time varied considerably. This startup sequence does not establish a gameplay or cross-title speedup.

The per-frame guest counters matched and sample frames 1, 21, 962 and 963 were byte-identical across all runs. Each native run recorded 84,759 hits, 26 misses and 67,668,535 committed bytes.

## Generated controls

Run `ctest --test-dir BUILD -R 'cpu\.(arm64_batches|complement_copy|rosetta)$'` and `BUILD/complement_copy_test --benchmark`. The following numbers are medians of five measurements in microseconds per 7,000-byte loop, with 100 loops per measurement. Both varying windows change on each iteration in the changing-input tests. The synthetic measurements exclude engine and helper creation. Other host work was active.

|Operation|Input|Scalar|Small batch|Rosetta|ARM64|
|---|---|---:|---:|---:|---:|
|Copy|Stable|2355.08|73.14|34.91|25.19|
|Copy|Changing|2241.51|61.97|94.88|33.22|
|Conditional update|Stable|3027.11|395.44|31.31|23.65|
|Conditional update|Changing|3136.48|326.01|132.28|31.08|

## Experimental platform paths

Real-time mode enables the following operations on immutable guest code.
Use `--experimental-native-blocks` to select them explicitly, including in legacy mode.

* The engine profiles short backward JNZ edges. After eight visits it decodes
  a register-only body of up to twelve 32-bit operations ending in SUB by one.
  Supported operations are MOV, ADD, SUB, XOR, OR and AND on EAX through EBX.
  The counter must be positive and the body may read it but cannot write it.
  A 128-entry local cache checks the PC, length and exact bytes before reuse.
  Every batch stays inside the instruction budget and deadline polling interval.
  Interior checkpoints and service stops prevent batching.
* REP MOVSB and REP STOSB can operate on checked forward data ranges. Unsafe
  overlap, direction flag, protected memory and partial mappings take the ordinary
  path. Unicorn executes the last byte and the zero-count termination.
* The native instruction guard routes candidate instructions to the adapter.
  Unsupported blocks stay on Unicorn. A static C++ executor consumes the decoded
  operations. No writable executable memory is created by this adapter.
* For immutable instructions that need no correction, the adapter remembers
  the instruction length and batching mode in the text cache. It bypasses the
  lookup for a service stop or a checkpoint inside the longest copy or fill pattern. Replacing code invalidates
  the text slot and its decisions. Failed runtime attempts are never cached.

The launcher prints `native_block_iterations`, `native_string_bytes` and
`plain_instruction_hits` at teardown.
A zero count means the corresponding path did no work for that workload.

## Profile-guided compilation

Use Apple Clang and a configured Release build. Keep the training directory
private and fresh. The following trains on generated inputs. To include a
representative workload, also run the instrumented launcher with a separate
profile path using `%p` for the process ID. Merge only the launcher profile
and the generated workload below. CPU qualification runs child processes
whose profiles can otherwise dominate the training data.

```sh
profiles=$(mktemp -d)
cmake -S . -B BUILD -DPS5_CPU_PROFILE_GENERATE=ON -DPS5_CPU_PROFILE_USE=""
cmake --build BUILD --target native_blocks_test ps5_live
LLVM_PROFILE_FILE="$profiles/%m-%p.profraw" BUILD/native_blocks_test --benchmark
xcrun llvm-profdata merge -o "$profiles/cpu.profdata" "$profiles"/*.profraw
cmake -S . -B BUILD -DPS5_CPU_PROFILE_GENERATE=OFF -DPS5_CPU_PROFILE_USE="$profiles/cpu.profdata"
cmake --build BUILD --target native_blocks_test ps5_live
BUILD/native_blocks_test --benchmark
```

PGO specializes the host CPU adapter at build time. It does not compile guest
binaries ahead of time. Clear both options to return to a standard build.

### Generated CPU measurements

Each row uses a generated 4,096-iteration loop or a 4,096-byte string operation
with Unicorn's native instruction guard enabled. Each cell is the median of
three run medians, in microseconds per invocation. Each run omits ten warm-ups
and measures 101 invocations. Engine creation and thread setup are outside the
timer. The PGO training data includes these workloads, so this measures the
trained cases only.

| Operation | Release control | Release blocks | PGO control | PGO blocks |
|---|---:|---:|---:|---:|
| Register ADD/XOR loop | 26.000 | 17.292 | 26.000 | 10.125 |
| REP MOVSB | 9.250 | 0.792 | 9.084 | 0.750 |
| REP STOSB | 8.833 | 0.667 | 8.833 | 0.667 |

The 150-frame live training input used neither the new register executor nor
the REP batches. It did reuse 463,284,205 immutable instruction decisions.
Classification calls fell from 488,465,924 to 25,181,719. These are adapter
counts over the full launch. Concurrent host work and training instrumentation
limit timing comparisons. The SSH results below use separate, non-instrumented builds.

### SSH comparison on Apple M1 Pro

Measured with tools/ssh_bench.py on macOS 26.3.1 using the same game image,
shader index, offscreen Metal output and headless audio. Each configuration
ran once for 1,803 frames. The table excludes frames 1–30. CPU measures the
engine interval including native work. CPU and GPU timings are milliseconds
per frame. The previous rows use archived measurements from the same host.

| Configuration | FPS | CPU mean | CPU p95 | GPU mean | GPU p95 |
|---|---:|---:|---:|---:|---:|
| Previous native | 19.120 | 17.678 | 18.723 | 12.568 | 20.114 |
| Previous Rosetta | 18.175 | 20.618 | 21.948 | 12.582 | 18.610 |
| Release, batching off | 18.103 | 20.688 | 21.969 | 12.558 | 19.222 |
| PGO, batching off | 19.335 | 17.239 | 18.256 | 12.561 | 20.918 |
| PGO, default batching | 18.414 | 19.772 | 21.056 | 12.566 | 19.394 |
| PGO, batching and experimental blocks | 19.637 | 16.349 | 17.345 | 12.788 | 19.886 |

The three PGO rows use the same executable with backend features. Default
batching alone regressed CPU p95 by 15.3% versus PGO with batching disabled.
The extended mode reduced CPU p95 by 5.0% versus that same control. It
recorded 567,993,233 instruction decision cache hits over the full launch,
zero native register loop iterations and zero native string bytes.

All six runs matched on four RGBA checkpoint hashes, frame order, dispatch
counts and fast service returns. Only frames 963 and 964 reported nonblack
pixels. This sequence measures opening and loading performance. Recheck on
sustained gameplay before choosing defaults from these timings.

## Gameplay comparisons

Use the same build settings, input replay and instrumentation. Freeze a unique dispatch sequence from the baseline load, an offset from its first frame to steady gameplay and an expected dispatch range. For example, the following run uses a 23-frame sample starting nine frames after the marker.

```sh
python3 tools/cpu_bench.py control/live.log candidate/live.log \
  --marker 88015,29619,27707 --skip 9 --frames 23 --dispatches 28000 31000
```

These values only describe that replay. Other recordings need their own marker. Compare frame order, captures and guest state separately. CPU elapsed time excludes rendering, shader preparation and presentation.
