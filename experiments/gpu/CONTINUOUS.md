# Continuous generated Metal execution

The [executor](../../src/gpu/metal/executor.hpp) produces native textures.
It does not accept guest submissions on behalf of a guest queue, issue
flips, signal a guest fence or determine whether a drawable was displayed.
The control below exercises generated work. A live frame still requires
an actual submission and independently correlated presentation evidence.

## Link the producer

On Apple platforms, link the Objective-C++ consumer to `ps5_gpu_metal`
and include `gpu/metal/executor.hpp`. The portable decoder remains in
`ps5_gpu`. Existing offscreen probes retain their synchronous `run`
entry point for byte comparisons. Use `Executor::submit` for presentation.

1. Get the device and a fresh nonzero session ID from the consumer.
   Construct one executor per session. The default capacity is two.
   The standalone benchmark also supports one and three slots.
2. Construct an `ObservedBatch` from a complete, validated PS5S snapshot.
   The plan owns the selected shader words and vertex records. Reuse it
   only while the input and resource versions are unchanged.
3. Submit strictly increasing sequences from one serial owner. A busy
   result transfers no ownership. Retry the same sequence after retirement
   if all slots are occupied. A concurrent submit can also return busy
   until the active encoder commits or rolls back its reservation.
   A rejection or an encoding exception schedules no callback.
4. Keep the returned ticket with the frame. Its session, sequence, slot
   and generation must all match. Completion can race the return from
   submit. Queue delivery to the consumer owner before inspecting any
   caller-side state that is published after submission.
5. A successful completion supplies a same-device, shader-readable
   RGBA8Unorm texture. A failed command supplies an error and no texture.
   Both results require explicit retirement. The callback runs outside
   the executor lock and can outlive the wrapper.
6. Never write to the delivered texture. Release the lease with
   `executor.retire(ticket)` only after the last GPU consumer finishes.
   A retained Objective-C reference alone cannot protect the contents
   after a slot has been retired.

## Handoff to MetalStream

[MetalStream](../../src/macos/metal_stream.h) is confined to the main
thread. Its queue holds two frames. Use its session ID for the producer
and keep at most two outstanding leases. Deliver in sequence order even
if a later producer callback arrives first.

| Producer field | Consumer field |
| --- | --- |
| ticket.session | FrameId.session |
| ticket.sequence | FrameId.sequence |
| ticket.slot | FrameId.slot |
| ticket.generation | FrameId.generation |

The aggregate field order differs between Ticket and FrameId. Map by name.
Pass the texture to `MetalStream::submit` and signal `complete` only for
successful GPU work. Record a requested flip independently. Either event
can arrive first. Stream 3 converts RGBA into the BGRA drawable on the GPU.
A matching receipt allows retirement after the consumer has finished.
Only a successful receipt with a positive presented time earns display
credit. Never turn a dropped drawable into a successful presentation.

Stop closes admission without waiting for shader compilation. A pending
encoder discards its uncommitted commands and returns `stopped` without
a lease or callback. Drain all committed callbacks. A stopped session
cannot restart. Ignore late output for presentation in the next session.
If the consumer abandons outstanding textures, discard the stopped owner
instead of recycling those textures into a new session.

## Reproduce the generated run

Use a Release build on Apple Silicon. The verification consumer checks
all 57,600 pixels per frame for 120 consecutive frames. Red and green
alternate. The last target starts blue in both cases, so a skipped final
draw fails. The timing consumer leaves all pixels on the GPU.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF
cmake --build build --target gpu_continuous --parallel 8
ctest --test-dir build -R '^gpu\.continuous\.' --output-on-failure
build/experiments/gpu/gpu_continuous --slots 2 --verify
for slots in 1 2 3 3 2 1 2 1 3 3 1 2 1 3 2
do
    build/experiments/gpu/gpu_continuous --slots "$slots"
done
```

## Mixed offscreen sequence

Add `--mixed` to alternate two generated [18-draw inputs](../../tests/gpu/mixed_sequence.hpp).
Each frame also executes 18 fill dispatches. Two immutable batches are
prepared before timing. One slot owns each submitted frame until its
completion has been consumed in sequence. The default remains two slots.

```sh
for slots in 1 2 3
do
    build/experiments/gpu/gpu_continuous --mixed --slots "$slots" --verify
    build/experiments/gpu/gpu_continuous --mixed --slots "$slots"
done
```

Verification checks all 320 × 180 final pixels on each of 120 completions.
A complete verification run reports `checked_pixels=6912000`.
The procedural draw adds an opaque sample to a background of (10,20,30,0).
Odd sequences produce RGBA8 (60,80,100,255) and even sequences produce
(15,45,120,255). Use the separate `gpu.metal.mixed_sequence` test for
pixel comparisons at every intermediate draw. Without `--verify`, the
consumer checks the texture metadata and retires its ticket without CPU
readback (`checked_pixels=0`).
Use that mode for timing. Neither mode measures presentation.

The mixed run checks the following counters after filling all S slots
and again at the end. N is the number of submitted frames at each check.

| Cached resource | Creations | Hits |
| --- | ---: | ---: |
| Textures | 11 × S | 11 × (N − S) |
| Fill buffers | 15 × S | 15 × (N − S) |
| Shader pairs | 6 × S | 6 × (N − S) |
| Render pipelines | 6 × S | 18 × N − 6 × S |
| Compute pipelines | S | 18 × N − S |

Pipeline hits include reuse within each frame. Allocated texture and
buffer bytes must stay constant after warmup. Process footprint may vary
with compiler and runtime allocations. CPU encoding and GPU intervals
overlap across slots, and a missing GPU timestamp contributes no sample.

### Two-slot mixed results

The table reports the median of three readback-free runs on Apple M3 Pro,
macOS 26.7.3, Apple Clang 21, Release CPU off, revision `f443886`. Each
process submitted and retired 120 generated frames. Percentiles exclude
the first use of each slot. All command buffers supplied timestamps.

| Metric | Two slots |
| --- | ---: |
| Total wall time | 95.01 ms |
| First CPU submit | 4.24 ms |
| Warm CPU submit p50 / p95 | 157 / 200 µs |
| Warm GPU duration p50 / p95 | 423 / 1,296 µs |
| Warm submit to callback p50 / p95 | 1,271 / 1,958 µs |
| Capacity stalls / total blocked time | 115 / 69.58 ms |
| Texture / buffer allocations | 22 / 30 |
| Texture / buffer hits | 1,298 / 1,770 |
| Shader translations / hits | 12 / 708 |
| Render pipeline creations / hits | 12 / 2,148 |
| Compute pipeline creations / hits | 2 / 2,158 |
| Retained texture and buffer storage | 30.625 MiB |
| Sampled peak process footprint | 231.6 MiB |

Three separate runs with verification each checked 6,912,000 pixels.
Each slot reused its allocations after its first frame. The producer
offers work without display pacing, so it often has to wait for a free
slot. These measurements cover offscreen execution of prepared batches.

## Mixed sequence with an additive color pass

Use `--mixed-color` to run 19 generated draws and 19 compute dispatches
per frame. Choose either `--mixed` or `--mixed-color`. The default
three-draw control and the 18-draw `--mixed` sequence remain available.

```sh
build/experiments/gpu/gpu_continuous --mixed-color --slots 2 --verify
build/experiments/gpu/gpu_continuous --mixed-color --slots 2
```

Draw 19 samples the earlier layer and adds its RGB contribution to draw
18's output. A final acquire precedes a full clear of 24,576 uint4 records
in a separate allocation. The clear leaves the output texture intact.
The offscreen consumer checks all 6,912,000 pixels with `--verify`.
Odd frames produce RGBA8 (94,147,234,255) and even frames produce
(149,112,154,255). Without `--verify`, the consumer retires native
textures without reading pixels and reports `checked_pixels=0`.

For 120 frames with two slots, the expected cache counts are as follows.

| Resource | Creations | Hits |
| --- | ---: | ---: |
| Textures | 22 | 1,298 |
| Fill buffers | 32 | 1,888 |
| Shader pairs | 14 | 826 |
| Render pipelines | 14 | 2,266 |
| Compute pipelines | 2 | 2,278 |

The probe also checks that retained texture and buffer bytes stay
constant after both slots have been used. It performs no presentation.

### Two-slot results with the color pass

Five separate processes at revision `25cd7e6` each verified all 6,912,000
pixels. Five more processes retired native textures without readback.
The table reports medians from those readback-free runs on Apple M3 Pro,
macOS 26.7.3, Apple Clang 21, Release CPU off. Warm percentiles exclude
the first use of each slot. Every command buffer supplied GPU timestamps.

| Metric | Two slots |
| --- | ---: |
| Wall time for 120 frames | 107.97 ms |
| First CPU submit | 3.83 ms |
| Warm CPU submit p50 / p95 | 162 / 196 µs |
| Warm GPU duration p50 / p95 | 466 / 1,578 µs |
| Warm submit to callback p50 / p95 | 1,419 / 2,196 µs |
| Capacity stalls / total blocked time | 114 / 82.74 ms |
| Retained texture and buffer storage | 31.375 MiB |
| Sampled peak process footprint | 232.9 MiB |

## Measurements for the default three-draw control

Apple M3 Pro, macOS 26.7.3, Apple Clang 21, Release CPU off, revision
1d292ac. Each column reports the median of five separate processes per
slot count in the order under [Reproduce the generated run](#reproduce-the-generated-run).
No display pacing or CPU readback was enabled. Application caches start
empty. The driver cache state is unknown.

| Metric | One slot | Two slots | Three slots |
| --- | ---: | ---: | ---: |
| Wall time for 120 frames, ms | 50.90 | 35.77 | 37.33 |
| First CPU submit, ms | 3.00 | 2.99 | 3.29 |
| Warm CPU submit p50 / p95, µs | 33 / 55 | 33 / 56 | 36 / 58 |
| Warm GPU p50 / p95, µs | 70 / 236 | 40 / 273 | 80 / 383 |
| Warm submit to callback p50 / p95, µs | 317 / 611 | 369 / 788 | 590 / 992 |
| Busy admissions | 119 | 115 | 109 |
| Time blocked on capacity, ms | 43.26 | 27.61 | 26.27 |
| Texture / buffer creations | 4 / 4 | 8 / 8 | 12 / 12 |
| Shader pair hits | 238 | 236 | 234 |
| Render / compute pipeline hits | 357 / 479 | 354 / 478 | 351 / 477 |
| Texture / buffer hits | 476 / 476 | 472 / 472 | 468 / 468 |
| Cached texture and buffer storage, MiB | 2.5 | 5 | 7.5 |
| Sampled peak process footprint, MiB | 191.0 | 198.7 | 206.3 |

CPU submit includes validation, encoding and command buffer commit.
The first use of each slot includes compilation and allocation. Warm
percentiles exclude those calls. GPU duration comes from command buffer
timestamps. Missing timestamps are counted and excluded. No GPU samples
were missing in these runs. Callback latency includes queueing. Intervals
overlap and cannot be added to compute wall time.

The producer offers work as fast as possible. A busy admission yields
until a consumer release, without polling. A stall measures that interval.
The process footprint is sampled after slot initialization and every ten
retirements. It includes runtime and compiler memory. Cached storage sums
Metal allocation sizes for live textures and buffers only. Each slot had
two translations, three render pipelines and one compute pipeline with
no additional creations after warmup. These results describe the generated
workload on this machine and do not predict interactive frame rate.
