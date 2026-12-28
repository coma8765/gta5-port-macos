# Measuring shared-memory candidates

Build a signed Release runner with source SMEM, an ARM program and
`PS5_ARM_OUTER_CLOCK=ON`. Run the checked lag-one comparison with host timing,
`PS5_EXPERIMENT_ARM_OUTER_UPPER=1` and `PS5_FEX_TIMING=1`. Compare the same
binary with `PS5_UMA_TRACE` unset and set to `1`. Keep stderr private.
Use a separate process per session. The trace retains two submissions of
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

## Registration boundary

The `live.shared_buffer` test is the only Metal registry consumer. It accepts
four-byte-aligned blit ranges inside one whole, uniform, host-page-sized
allocation. Split mappings, padding, incompatible permissions, outstanding
fences and registration failures decline. The registry is per device and
retains up to sixteen entries. Mapping changes conservatively invalidate all
entries through the memory epoch. A Metal buffer retains its allocation
through its deallocator block. A view must be reacquired after mapping changes.

No worker may use these views for live rendering. Enqueue currently precedes
installation of deferred-write fences and retirement releases the page fences
before owner publication. A backing reference prevents deallocation but does
not prevent competing accesses or roll back a failed GPU store. Keep the
staged path until protection precedes handoff and failure cannot expose
partial bytes.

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

Keep diagnostics opt-in and registration limited to the probe. Its first
registration took 39.6 µs on one run. The next 10,000 lookups averaged 17 ns
and created no additional buffers. These are lookup costs, not frame savings.

The first destination to evaluate after ownership is proven is the 3840×2160
flip. Its tiled extent is 33,423,360 bytes including padding. All 120 outputs
already used GPU tiling. The first input candidate is sampled linear storage,
where all traced bytes matched the previous submission. Even unchanged data
requires a lease or immutable snapshot. The trace has no coverage of guest
instruction reads after publication. It cannot justify deferred materialization.
No direct writeback, input sharing, texture residency or narrower waits are
enabled by this experiment.
