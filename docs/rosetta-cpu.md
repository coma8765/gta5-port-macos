# Experimental Rosetta 2 CPU acceleration

On Apple silicon with Rosetta installed, use the signed Release build with the adjacent x86_64 helper.

```sh
cmake --build BUILD --target ps5_live complement_copy_test
ctest --test-dir BUILD -R '^cpu\.(complement_copy|rosetta)$' --output-on-failure
BUILD/complement_copy_test --benchmark
BUILD/ps5_live "$IMAGE" --execute-launch --experimental-rosetta --dynamic-agc
BUILD/ps5_live "$IMAGE" --execute-launch --experimental-rosetta --legacy-gpu-support
BUILD/ps5_live "$IMAGE" --execute-launch --experimental-rosetta --shader-library CACHE --realtime-frames 1
```

Place the flag immediately after the launch mode. Omit it to run the normal Unicorn path. Metal remains on the arm64 side. The helper checks that it is translated. A missing helper or failed handshake stops the requested experiment. Keep both binaries in a trusted directory. The helper is a trusted, hardened process, without a general OS sandbox.

## Scope and isolation

Only two fully matched, counted byte loops qualify for offload. One copies complemented bytes and the other conditionally updates them. Unicorn executes other code. The parent validates immutable instruction bytes, permissions, bounds, aliases, stop points and budgets. It sends a versioned header and at most 4 KiB per operand over a private socket. The helper executes fixed compiled operations and receives no guest code to execute or guest addresses to dereference. The parent checks the complete returned data and change bits before writing guest state. It owns all register, flag, polling and memory effects.

Each engine retains up to 32 validated windows. A hit requires matching operation, index coverage and byte equality for every input the dispatch may consume, including the current destination for updates. This costs up to 512 KiB of cache payload per enabled engine. Logs distinguish requests, hits, blocks, committed bytes, charged instructions and failures.

## Measurements

Generated controls on Apple silicon measured median microseconds per 7,000-byte loop over five runs of 100 loops. The changing pattern edits two input bytes per loop. Setup and helper startup are excluded. The small-batch column is the generated CPU control.

| Input | Scalar Unicorn | Small batches | Rosetta with cache |
|---|---:|---:|---:|
| Stable copy | 1089.58 | 40.82 | 23.37 |
| Stable conditional update | 1312.46 | 198.25 | 20.62 |
| Changing copy | 1075.39 | 41.33 | 52.01 |
| Changing conditional update | 1322.18 | 202.01 | 57.69 |

A separate local realtime integration based on 703edec used this helper and cache with headless audio and offscreen Metal. Those measurements predate the integrated CLI. The two modes used the same binary and shader index. The hybrid ran first. Each completed 963 frames with matching dispatch counters and four identical sampled images, including the visible menu.

| Measure | Default realtime Unicorn | Rosetta with cache |
|---|---:|---:|
| FPS, frames 31–150 | 9.481 | 10.134 |
| FPS, frames 31–963 | 7.173 | 7.860 |
| Median CPU ms, frames 31–963 | 46.578 | 45.128 |
| p95 CPU ms, frames 31–963 | 53.358 | 53.309 |
| Median GPU ms, frames 31–963 | 61.707 | 58.939 |

CPU p95 uses nearest rank on the 933 measured CPU intervals. The hybrid recorded 26 requests, 84,759 validated hits and zero helper failures. GPU times and concurrent host load varied. CPU p95 barely changed. Changing copy was slower than small batches. The results include batching and reuse, so this pair cannot isolate a translation speedup. The flag stays opt-in.
