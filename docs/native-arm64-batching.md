# Native ARM64 batching and caching

Place the CPU option immediately after `--execute-launch`. Unicorn remains the default.

```sh
BUILD/ps5_live "$IMAGE" --execute-launch --experimental-arm64-batching \
  --experimental-realtime "$LIBRARY" --headless-audio \
  --realtime-frames 963 --realtime-samples "$NEW_DIRECTORY"
```

Omit `--experimental-arm64-batching` for the control. The ARM64 option is mutually exclusive with `--experimental-rosetta`. Both use the same preflight, 4 KiB windows, engine-local 32-entry cache, operand equality checks, guest scheduling boundaries and commit rules. The ARM64 path computes the results from checked snapshots in the parent process. It creates no helper, socket or guest executable mapping. The Release object contains vectorized 16-byte complement and comparison instructions. Unicorn executes all other guest code. Metal stays on the host.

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
