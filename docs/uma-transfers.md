# Measuring shared-memory candidates

Build a signed Release runner with source SMEM, an ARM program and
`PS5_ARM_OUTER_CLOCK=ON`. Run the checked lag-one comparison with host timing,
`PS5_EXPERIMENT_ARM_OUTER_UPPER=1` and `PS5_FEX_TIMING=1`. Compare the same
binary with `PS5_UMA_TRACE` unset and set to `1`. Keep stderr private.
For the original staged control, set `PS5_UMA_DIRECT=0` and leave shared
inputs and residency unset. Use a separate process per session.
The trace retains two submissions of
diagnostic snapshots on the owner thread and emits per-resource records.
Use an untraced run for performance decisions.

```sh
python3 -IB tools/uma_transfers.py "$log"
python3 -IB tools/uma_transfers.py "$log" --first 1821
```

The last return must drain the session. Capture is charged to the submitting
return. Metal and writeback bytes are charged to the publishing return.
The analyzer validates publication order, resource byte totals, host clock
boundaries and GPU exclusion against the outer clock and frame receipts.
The observer runs after the retirement timestamp. Its cost belongs to
publication. Worker time can overlap the owner and is reported separately.

* Capture rows describe guest payloads at the indicated read or snapshot
  boundary. Generation zero means unknown ownership. Unchanged bytes require
  an exact match of class, address, size, mapping generation and payload in
  consecutive submissions. Multiple reads still count multiple times.
* SMEM plans compare ordered ranges including pointer provenance. An empty
  plan is always reported separately. Plan reuse implies no payload guarantee.
* Metal rows separate blit and tile passes from CPU staging. CPU tiling
  includes a full copy of each partial edge tile plus the active pixels.
  A leased fill and a GPU-tiled flip still require guest publication.
* Movement includes the engine write API and invalidations. Label stores,
  checks and observation are separate. Remaining publication includes validation,
  queue bookkeeping and instrumentation. Tracked host bytes exclude labels,
  trace snapshots, incidental container copies and uninstrumented reads.
  Capture reads do not establish whether guest code read an output before
  overwrite.

## Guest reads before overwrite

Use `PS5_UMA_TRACE=1 PS5_UMA_WATCH=1` for a separate diagnostic run.
Analyze a drained trace with `python3 -IB tools/uma_transfers.py "$log" --allocations`.
Leave both variables unset for a control. Transfer tracing alone records
output identity without forcing guest loads through the read watch.

After successful publication the owner associates the live output bytes with
their producer sequence and original guest address. A load that triggers
retirement is counted against the newly published bytes. CPU stores, host
writes, unmaps and later GPU publications remove only the overwritten portion.
The current direct-memory model has one guest mapping per allocation. Do not
infer physical alias independence from these address intervals on other models.

The watch invalidates cached grants and routes observed pages through checked
execution. Ordinary operands use the Unicorn memory hook. Instruction helpers
use checked memory. Host capture reads and instruction fetches are excluded.
Use completed runs only, since the normal hook runs before the operand access.
The watch changes execution routes, so its timings cannot size a speedup.

* `guest_read_events` counts intersections with live producer spans. A load
  across a partially overwritten range can emit more than one event.
* `guest_read_bytes` counts traffic including repetitions.
  `guest_unique_read_bytes` counts the union per published version.
  The report groups reads by the return that published their producer.
* `--allocations` groups capture and output rows by class, allocation generation,
  base, offset and size. Generation zero preserves unknown attribution.
  A missing watch omits read counts. A watched output with no observed reads
  reports zero. Observation ends at the drain, so the last output may still
  be consumed outside the measured interval.

### Small local control for #1068

Run `ctest --test-dir "$build" -R '^cpu[.]uma_reads$' -V` with a signed
Release build. Each sample executes 64 four-byte loads and one branch in
Unicorn. Five warmup samples precede 100 timed samples. The control installs
no watch and emits no records. The diagnostic writes to a temporary stream.
Times below are nanoseconds per sample from one local run.

| Watch | Mean | p95 | Worst | Records including warmup |
|---|---:|---:|---:|---:|
| Off | 800 | 834 | 834 | 0 |
| On | 20,347 | 23,958 | 48,208 | 6,720 |
| On | 20,979 | 26,667 | 41,250 | 6,720 |
| Off | 795 | 833 | 1,000 | 0 |

The watch added about 19.87 µs per 64-load sample. In the separate deferred
publication test, a four-byte load joined the producer, a one-byte store
replaced offset one, and the next four-byte load consumed offsets zero, two
and three. That yields seven bytes of traffic and four unique bytes. The
host read and remapped page contributed no events. These synthetic checks
do not measure game read frequency.

## Registration boundary

The registry accepts four-byte-aligned blit ranges in a whole, uniform
allocation with no host padding. Sixteen entries per device retain the
physical owner through Metal's deallocator. Permission changes advance that
allocation's generation. A sliced or remapped allocation cannot satisfy
an old lease, even at the same guest address.

The owner checks admission and starts any preparation thread before installing
the fence under the queue lock. Nothing fallible follows installation before
handoff. If deferral declines, the owner stays paused until publication.
The engine serializes guest execution, host access and worker handoffs. A
conflicting access joins the owner callback. The callback has exclusive
access while guest execution is suspended and waits for the renderer before
touching guest bytes. Mapping changes drain pending work first. Failed
retirement poisons the engine. Never let a renderer escape with outstanding
GPU work.

For speculative writes, the transaction requires a completed GPU backup
before mutation. An uncommitted transaction restores the exact slice after
the worker joins, including padding. Only a validated owner publication
may discard that backup. The synchronous backup costs a GPU copy and wait.

## Animal Well diagnostic replay

Signed Release on base c0f1a9f, one CPU profile, lag one, trace off/on/on/off. Each run matched
the checked replay on 1,940 frame identities, 15 outputs, terminal state and
logical guest work. Physical routes matched the single-graph reference on
every return, including 4,223,895 compiled scalar dispatches. The exclusive
lease was busy. These shared-host measurements are diagnostic only.
Values are mean/p95/maximum milliseconds. CPU is the outer upper bound.
Host excludes calibrated blocked GPU time once. Joint counts require CPU at
most 10 ms and adjusted host at most 16 ms.

### Returns 1822–1940

| Trace | CPU | Adjusted host | Wall | Capture | Publication | Residual wait | Joint |
|---|---|---|---|---|---|---|---|
| off-1 | 16.675/19.614/26.584 | 26.510/34.157/42.772 | 52.928/66.894/84.989 | 3.566/4.801/6.944 | 1.638/2.132/3.202 | 3.097/4.432/6.146 | 0 |
| on-1 | 17.481/21.995/43.215 | 31.116/42.891/238.220 | 72.086/81.040/281.670 | 5.382/8.773/17.475 | 1.717/2.680/11.067 | 4.934/4.632/209.058 | 0 |
| on-2 | 17.387/19.750/25.671 | 29.345/32.509/57.206 | 41.265/45.909/73.108 | 5.262/6.171/16.175 | 1.685/2.558/4.857 | 3.381/4.129/19.441 | 0 |
| off-2 | 16.599/17.974/25.969 | 26.179/28.287/36.473 | 37.291/39.595/52.162 | 3.341/3.747/4.136 | 1.598/2.076/4.413 | 3.074/3.579/6.391 | 0 |

Each traced run tracked 8,880,651,404 host bytes plus 242,880 label bytes.
Mean adjusted host difference with tracing was +3.886 ms.

### Returns 1821–1940

| Trace | CPU | Adjusted host | Wall | Capture | Publication | Residual wait | Joint |
|---|---|---|---|---|---|---|---|
| off-1 | 16.791/19.614/30.580 | 26.698/34.157/49.004 | 53.094/66.894/84.989 | 3.593/4.801/6.944 | 1.638/2.122/3.202 | 3.118/4.432/6.146 | 0 |
| on-1 | 17.488/21.423/43.215 | 31.112/39.534/238.220 | 72.144/80.555/281.670 | 5.382/6.960/17.475 | 1.717/2.610/11.067 | 4.918/3.964/209.058 | 0 |
| on-2 | 17.382/19.397/25.671 | 29.352/32.392/57.206 | 41.269/45.681/73.108 | 5.260/6.159/16.175 | 1.694/2.558/4.857 | 3.385/4.035/19.441 | 0 |
| off-2 | 16.598/17.973/25.969 | 26.179/28.255/36.473 | 37.286/39.494/52.162 | 3.339/3.701/4.136 | 1.597/2.068/4.413 | 3.076/3.521/6.391 | 0 |

Each traced run tracked 8,954,456,384 host bytes plus 244,904 label bytes.
Mean adjusted host difference with tracing was +3.794 ms.

### Primary window byte counts

| Guest to capture | Bytes | Unchanged bytes |
|---|---:|---:|
| commands | 10,346,764 | 0 |
| provenance | 11,854,896 | 11,319,264 |
| scalar | 2,856 | 2,856 |
| vertex_descriptor | 398,400 | 398,016 |
| vertex | 114,179,328 | 70,953,408 |
| smem_verify | 11,854,896 | 11,319,264 |
| smem_root | 99,008 | 98,624 |
| smem_buffer | 176,120 | 2,856 |
| sampled_linear | 1,025,661,952 | 1,025,661,952 |
| attachment_tiled | 327,548,928 | 0 |

| Metal to guest | Outputs | Guest writes | CPU staging | GPU blit | GPU tile |
|---|---:|---:|---:|---:|---:|
| target/cpu_tile | 2,594 | 1,491,861,504 | 1,810,589,696 | 1,067,673,600 | 0 |
| fill/fill_lease | 166 | 65,273,856 | 0 | 0 | 0 |
| flip/gpu_tile | 120 | 4,010,803,200 | 0 | 3,981,312,000 | 4,010,803,200 |

There were 118 repeated nonempty plans, one new plan and no empty plans.

First trace publication breakdown in ms

* checks 0.003/0.005/0.016
* movement 1.157/1.779/2.509
* labels 0.062/0.017/5.714
* observe 0.482/0.870/3.722
* unclassified 0.012/0.025/0.058

Return 1822 published 1821. Movement took 1.240 ms within 1.711 ms of publication.

Return 1940 published 1939 and 1940. Movement took 2.195 ms within 3.022 ms of publication.

## Rollout

Diagnostics remain opt-in. In the original probe, the first
registration took 39.6 µs on one run. The next 10,000 lookups averaged 17 ns
and created no additional buffers. These are lookup costs, not frame savings.

The initial measurements identified the 3840×2160
flip as the first writeback candidate. Its tiled extent is 33,423,360 bytes including padding. All 120 outputs
already used GPU tiling. The first input candidate is sampled linear storage,
where all traced bytes matched the previous submission. Even unchanged data
requires a lease or immutable snapshot. The historical replay above predates the watch and has no coverage of guest
instruction reads after publication. It cannot justify deferred materialization.

### Direct tiled flip

Optimized realtime replay uses direct writeback by default for eligible
RGBA8 flips of at least 16 MiB. Set `PS5_UMA_DIRECT=0` to bypass pinning
and restore staged writeback. Explicit `1` selects the default. Other
explicit values use staging. Direct writeback requires complete tile columns,
a canonical layout, an exact final draw writer, validated padding and an aligned, pinned
Metal subrange. A declined pin, registration, pipeline or backup uses staging.
The GPU always completes before the owner validates the version. A failed
transaction restores the old slice. The owner invalidates metadata and
publishes labels only after validation. All other outputs retain their copies.

The `direct_tile` transfer path charges the full guest extent, zero CPU
publication bytes and a separate GPU backup. Backup time includes submission
and waiting. The backup and serialization may cost more than the saved copy.
The local swizzle test checks subrange guards, padding and byte identity.
Lag zero still completes each submission before the guest resumes.

### Resident attachments

`PS5_UMA_RESIDENT=1` permits one authoritative non-flip render target up
to 8 MiB on optimized replay. Only complete tiles in a standalone private
2D texture qualify. The owner serializes rendering and detaches the successful
texture from the writable pool. Matching initial attachments use a GPU blit
to a fresh destination. This preserves the old version on cancellation or
failed work. Live consumers retain their own references until completion.
Different layouts, partial tiles, unpinnable spans and read-watch runs use
staging.

The ordinary deferred-writer fence includes the full guest range. A CPU
read, partial store, conflicting mapping transition, incompatible capture,
eviction or final drain materializes the bytes before continuing. A newer
whole-surface writer on the identical allocation and generation can replace
the version under the same fence without converting the old image. Labels
follow fence installation. A failed readback prevents execution from resuming.

The analyzer reports reuse blit traffic, conversions avoided, peak outstanding
guest bytes and materialization latency. Physical memory can also include an
in-flight consumer, its source and a temporary readback buffer. Materialization
time is diagnostic and can overlap an existing owner interval. Synthetic
chains cover RGBA8, RG16F and RGBA16F. The default remains staged pending
application measurements of GPU reuse and first-read stalls.

### Shared linear inputs

The primary window captured 1,025,661,952 unchanged sampled bytes. Set
`PS5_UMA_INPUTS=1` for realtime submissions to borrow validated linear
RGBA8 inputs. The owner checks the generation and excludes mutation through
completion. Missing or split mappings use the owned snapshot. A misaligned
pitch, unsupported device or failed view uses an upload from the pinned span.
No shared view enters the mutable texture cache.

With tracing, compare `input_leases.capture_bytes_avoided` against
`direct_bytes` and `host_upload_bytes`. An upload still costs a transfer.
A direct binding may replace a control cache hit. Compare sampled backing
time and waits separately. The synthetic Metal draw checks nearest and
linear sampling over two updates with one registration. The conservative
owner can lose overlap, so this remains off by default.

### Conflict-based waits

With frame lag enabled, direct flips use the existing single outstanding
submission and its write fence by default. Set `PS5_UMA_CONFLICTS=0` to
serialize pinned flips. Shared inputs still require `PS5_UMA_CONFLICTS=1`
to overlap guest execution. Resident attachment transitions stay serialized.
A fill checks its full extent before changing the first byte.

* CPU and GPU reads of the same pinned allocation can overlap. Any CPU
  write to a GPU input waits. A GPU writer excludes CPU reads and writes.
* The engine pins the complete physical allocation, validates its generation
  and fences guest subranges before dispatch. Backings have a single guest
  mapping. Protection changes and unmaps drain before reuse. A crossing load
  checks every intersecting range. Overlapping writers dominate readers.
* The next GPU submission waits for its predecessor. Release labels are
  writers. Unknown ownership or failed admission keeps the owner paused.
  There is no new version pool or per-instruction global lookup. Existing
  page guards can still route unrelated accesses through a slower path.

In a focused FEX test a CPU load, a guest load and a disjoint fill ran
without retiring the reader. A guest store retired it once. A load crossing
into an adjacent writer joined before access. The same suite checks mapping
reuse and idempotent final drain. These are ordering results only.

With `PS5_UMA_TRACE=1`, `conflicts.by_trigger` groups owner intervals from
trigger to resume. Per-event completion and calibrated GPU exclusions split
the wait. Never add the interval to total host time. Mixed returns keep
unassigned residual time. Terminal waits after the last return are reported
separately. Compare the existing CPU and host percentiles and joint budget
counts with the same window and lag setting. The local tests do not establish
gameplay timing, memory pressure or frame parity. Shared inputs and residency remain opt-in.
