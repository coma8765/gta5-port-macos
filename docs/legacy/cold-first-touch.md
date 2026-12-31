# First-touch owner (#1125)

For first-touch execution use a separate checked Release build without
linked headers, static launch or replay. The [live worker](../../experiments/live/arm_launch.hpp)
sets `PS5_EXPERIMENT_ARM_COLD=1` automatically. Standalone CPU fixtures
can set it explicitly. See the [ARM64 preparation paths](../architecture/README.md#how-the-arm64-code-is-prepared).

The [compiler](../../src/cpu/cold_compiler.cpp) reports
`ARM_COLD_UNAVAILABLE jit_write_protection_unsupported` if per-thread JIT
write protection is unavailable or `ARM_COLD_UNAVAILABLE jit_allocation errno=N`
if the mapping fails. In either case [live execution](../../src/cpu/unicorn.cpp)
stops with `arm_runtime_unavailable` before guest entry. The
[signed probe](#signed-capability-probe-1192) exercises checked recovery
separately.

## Original first-touch experiment

A session owns one 16 MiB MAP_JIT slab and a bounded index of 131,072
positive and negative records. Decode begins at a reached guest PC.
Each block ends at a transfer, data operation, service, unsupported
instruction or 16 instructions. Both halves of an instruction crossing
a page require immutable executable access. Publication copies only
compiler-generated words under JIT write protection and synchronizes
the instruction cache. A text generation change revokes every entry before
space is reused. Exhaustion uses checked execution.

The supported subset includes 32/64-bit MOV, LEA, register and immediate
arithmetic, direct and conditional jumps and register JMP. A single
naturally aligned RAM operand uses the existing page-rights and GPU checks,
then an acquire load or release store. The owner reconstructs arithmetic
flags from the final definition. It leaves TLS, SIMD and FP state with
the existing engine. Finite requests retain their original poll cadence.
Unlimited native work checks cancellation at block boundaries.

The owner lends checked FEX one instruction at an unsupported PC. A refill
can retry the same PC. No progress and no new proof returns control to
the existing precise reference adapter. An INT3 advances the resume PC
exactly once. Cumulative `ARM_COLD` rows separate native charges, checked
attempts, memory denials and compile and publication time. Combine them
with `FEX_COMPILE` and `FEX_FRAME` for checked compiler and reference costs.
The optional trace sink receives monotonic intervals and miss reasons.

Build `cold_guest_test` and `fex_frontend_chain_test`, then run
`ctest --test-dir build -R '^cpu.cold_(guest|first_touch)$' --repeat until-fail:2`.
The fixture checks the disabled control, LAHF handoff, service resume,
direct loops, cancellation, SIMD continuity, invalid instructions, precise
faults, prefix cuts and a second-page rewrite. The direct-loop sample
covers 31 batches of 8,192 iterations. In a shared-host diagnostic the
initial C5 test emitted three blocks (80 bytes) and recorded one negative
lookup, one checked attempt and one reference charge. The warm loop
retired 761,856 native instructions without further compilation or
checked calls. Application startup and frame costs remain unqualified.

## Signed capability probe (#1192)

Build `cold_capability_test` and run
`ctest --test-dir build -R '^cpu[.]cold_capability$' -V --no-tests=error`.
The test verifies both executables' signatures, hardened runtime and sole
allow-JIT entitlement. Each checks the selected owner before guest entry,
runs the same 15-instruction loop and verifies the final service trap and
registers. A supported host must execute all 15 instructions natively.
Allocation failure, invalid signing and unexpected execution fail the test.

The second executable always vetoes JIT support at build time. It and any
unsupported host must retire all 15 instructions in checked FEX with zero
cold probes, publications, native calls or reference fallback. Read
`ARM_COLD_CAPABILITY simulated=0` for the actual host and `simulated=1`
for the recovery control. A result of `native=unavailable` proves checked
recovery only. The probe leaves all existing native assertions in place.

## Native links (#1126)

The compiler also supports relative CALL, register CALL and near RET.
A call validates its full aligned stack write before pushing a return
PC. RET reads the live stack slot, validates the target and commits RSP.
Each indirect site caches two guest PCs and their verified entries.
Overflow uses the bounded index. A direct edge retains the destination
record for each successor. Only unconditional and final-ZF register-only
self-loops branch inside emitted code. Those loops poll the cancellation
byte and honor the original charge limit. Other edges stay in the native
owner and call an emitted leaf.

Workers transfer ownership synchronously. No job retains an entry when
the next job starts. Index keys encode normal or single-step mode, and
every record carries the executable generation. Old records reset lazily
before reuse. The table drops stale records under capacity pressure.
`ARM_COLD_LINKS` counts generated invocations separately from logical
block visits, including visits linked within one invocation. Use the
invocation count for native calls when comparing against checked calls.

Run `cpu.cold_links` and `cold_links_test --benchmark` from the same build.
The unlinked control uses the same emitter with lookup caches disabled
and a single iteration per leaf. These shared-host diagnostics used 31
alternating pairs on an Apple M3 Pro. Times are microseconds per batch.

| Case | Unlinked median / p95 | Linked median / p95 |
|---|---:|---:|
| Direct loop | 75.750 / 79.417 | 16.208 / 16.458 |
| Register CALL, one target | 390.125 / 818.458 | 283.375 / 496.958 |
| Alternating two targets | 371.459 / 848.542 | 292.250 / 516.542 |
| Cycling 32 targets | 379.500 / 971.250 | 351.833 / 673.084 |
| Two worker transfers with invalidation | 22.792 / 46.125 | 24.042 / 44.459 |

The four branch rows measure thread CPU for 8,192 iterations including
the loop work and final state checks. The worker row measures wall time
for two handoffs and recompilation. It shows no median improvement.
The engine fixture separately verified one emitted invocation per warm
batch and zero further checked calls. These fixtures do not measure
gameplay dispatcher share.

### Fixed successors at checked and service boundaries

A direct successor can retain the same-generation record for an
unsupported instruction or INT3. This skips the repeated lookup. The
owner still checks fetch at an unsupported PC and returns to the usual
checked path. Service state, budgets and stop PCs stay with the caller.
Missing executable fetches and capacity failures never install a link.
Indirect sites still cache generated entries only.

`ARM_COLD_LINKS` separates `direct_negative_hits` and `direct_service_hits`
from `direct_hits` for generated work. None of the boundary hits count as
generated invocations. `cpu.cold_links` exercises both fixed successors,
index growth, code replacement, missing fetch and unchanged indirect
misses. `cpu.cold_first_touch` compares warm checked, service and fault
exits with Unicorn.

`cold_links_test --boundaries` times 8,192 owner calls through the
boundary, excluding checked execution and service bodies. Each signed
Release process ran one warm-up and 31 timed batches on a shared host.
The same fixture was linked with the owner at `7c7ebb22` and the updated
owner. Values are median thread CPU microseconds per batch.

| Fixed target | Before / updated | Before / updated, launch order reversed |
|---|---:|---:|
| LAHF | 149.625 / 119.291 | 139.875 / 126.291 |
| INT3 | 141.834 / 116.834 | 137.167 / 119.375 |
| Native NOP control | 183.875 / 179.792 | 174.167 / 174.541 |

Across all 32 batches each boundary dropped from 262,144 direct misses
to one. The native control had one miss in both builds. These samples
measure lookup overhead only and cannot establish a frame-time gain.

## Cold memory, services and workers (#1127)

The first-touch owner reuses the generated owner's host-worker and GPU retirement
paths. The first guest runs on the caller. Each runnable child gets one
persistent host thread. A timer, queue wait or parked import keeps its
worker until retirement or explicit release. GPU callbacks borrow the
caller synchronously. Guest quanta remain serialized.

```text
Cold owner
  MOV / CALL / RET -> local range with matching rights -> full-width access
                       miss -> checked window -> decline at exact PC
  E8 -> FF25 -> live slot, stack and helper policy
                       hit -> update XMM0 -> checked RET -> continuation
                       declined -> INT3 with pushed return
                       interrupted after effect -> pending C3
  child -> persistent worker -> park / wake on same host -> release
```

The cold owner borrows ranges for one exclusive run. Every access checks
its full width against a matching range. The underlying window checks page
rights, GPU fences, watches and mapping epochs on a miss. Unaligned MOV
uses an ordered copy after proving all bytes. Local ranges are cleared
before calling a service. A paused mapping change invalidates the retained
window through the existing memory epoch. Debug assertions independently
check borrowed pointers.

The scalar path requires an admitted session, an unrestricted main-thread
request and the runtime's validated import policy. It handles only a direct
CALL through a RIP-relative PLT jump. The helper runs under the current
caller, slot, stub, stack and FP checks. It updates only XMM0's low float.
A changed return or cancellation after the effect publishes a pending RET.
A checked instruction ends eligibility in this dispatch. Unsupported calls
and service families keep their ordinary exits. Cumulative
`ARM_COLD_SERVICES` records helper calls, admission declines and pending
returns. `ARM_DEADLINE` and `ARM_DUE` count per-frame deadline reads and
bypasses when detailed timing is enabled. Finite limits still apply.

### Counting cold RAM checks

Set `PS5_ARM_COLD_GRANTS=1` in a separate C8 diagnostic run with
`PS5_ARM_MEMORY_STATS=OFF`. The cold owner reads this setting once at
construction. It counts grants only with an active C8 observer and the
exact value `1`. Leave it unset during normal timing. The observer then
keeps its compiler and admission counters without recording each RAM
resolution. This setting never changes which accesses are granted. Each
`ARM_COLD_GRANTS` row contains cumulative counters. Subtract the previous
return for one frame, or subtract frame 1821 from 1940 for the 119-frame
gameplay window. A missing row means the measurement is unavailable.
No address or per-access timer enters this record.

The prefixes `scalar`, `vector`, `stack` and `service` identify scalar and
vector operands, implicit stack operations and the scalar helper's CALL
push respectively. For each prefix use these identities.

| Count | Calculation |
|---|---|
| Resolution attempts | `reuse + proofs` |
| Local writable range hits | `reuse - read_reuse` |
| Local read-only range hits | `read_reuse` |
| Epoch-checked window hits | `proofs - refills` |
| Successful backing and rights refills | `refills - denied` |
| Failed window requests | `denied` |
| Local writable range publications | `grants` |
| Local read-only range publications | `read_grants` |

With both publication counters, `proofs = grants + read_grants + denied`.
Earlier traces omit the read-only fields.
`stack_guard` and `vector_guard` count rejections before a resolution.
`unaligned` counts ordered scalar copies. The helper's live import slot
uses the ordinary TLB. Its reads, fills and denials appear under `slots`,
`slot_fills` and `slot_denied`. A rejected candidate can still execute
an ordinary CALL. Count helper transfers from `handoffs` and local slots
cleared immediately before transfer from `revoked`. The latter excludes
automatic expiry at owner return.

### Measuring mapping CPU share

The 2% criterion concerns CPU time. A refill fraction cannot establish
it. A separate paired run needs CPU-time attribution for the same
gameplay frames and owner threads, with equal guest charges and outputs.
Count range and epoch checks, refills, backed-page and GPU rights checks,
mapping changes and invalidation, checked-path translations and service
memory guards. Include inlined operations. Attribute nested intervals
once and exclude payload loads and stores. Divide the resulting mapping
CPU time by full CPU-runtime thread time across the same frames. Report
the aggregate and per-frame share. Exclude GPU execution and waits from
both. Compare to an uninstrumented run for probe cost.

The optional `PS5_ARM_MEMORY_STATS=ON` build times each window probe,
including warm hits. Its `ARM_COLD_MEMORY.mapping_ns` excludes local
range hits, slot checks, mapping changes and work outside this helper.
Neither trace provides complete timed attribution. Keep the gate open
until that coverage and instrumentation error are accounted for.

### Grant counter checks

Build `cold_grants_test` and run `cpu.cold_grants` twice with each
memory-statistics setting. The signed test checks trace-on and trace-off
execution, including revocation, alignment, slot fencing, admitted and
declined helper callbacks and the resumed stack load. With detailed
clocks enabled it independently reconciles the two counter sets.

Compare `cold_grants_test --bench`, `cold_grants_test --trace --bench`
and `PS5_ARM_COLD_GRANTS=1 cold_grants_test --trace --bench`.
The writable source cases perform 4,096 loads on one page in one owner
run or 4,096 separate runs. Across the warm-up and 31 timed batches both had
exactly one window refill. The single-run case had 32 proofs and
131,040 local reuses. The split case had 131,072 proofs and no reuse.

These shared-host Release measurements give median thread CPU µs per
batch. The same fixture ran in six pairs with reversed launch order.
The comparison owner at `266dfcf3` already supported the cold trace.
The traced runs below include grant accounting on the updated build.
Per-proof timers were disabled.

| Owner and trace | One run | Split runs |
|---|---:|---:|
| Previous, off | 89.6 | 117.4 |
| Updated, off | 90.1 | 118.1 |
| Previous, on | 94.3 | 152.4 |
| Updated, on | 93.3 | 154.8 |

A separate process with both diagnostics enabled measured 919.6 µs
for split runs. This illustrates why proof clocks belong in a separate
diagnostic. The count-only trace also has overhead.

With grant accounting isolated, six paired launches alternating order
compared the same signed Release binary with the C8 observer always
enabled. For writable-source loads, the median of the six batch medians
was 101.4 µs by default and 102.3 µs with grants. The split case measured
167.2 and 175.2 µs respectively. This shared-host fixture cannot attribute
variation in application replay times.

### Read-only local grants

Four local slots retain writable extents. One separate slot can borrow
the exact current window for reads. A read proof may cover ordinary
read-only RAM or only the pages validated during a GPU fence or mixed
permissions. The slot points at live storage. It grants no immutability,
and writes skip it entirely. The owner clears all five slots before
calling a helper. Even a read following an accepted helper must probe
the current window again.

`cpu.cold_grants` tests read-to-write revalidation, a denied store without
modification, a protected second page, a GPU read watch installed during
a helper, and replacement backing at the same address. The benchmark
uses the same commands as above with per-proof timers off. Signed Release
processes ran in 18 groups, cycling all six launch orders. Each value is
the median of 18 process medians in thread CPU µs for 4,096 iterations.
The middle control forces inlining of `Access::resolve` and `query` on
the earlier owner to isolate the additional slot.

| Loop | Earlier owner | Earlier, inlined | Read slot, inlined |
|---|---:|---:|---:|
| Writable source | 89.5 | 89.3 | 87.6 |
| Read-only source | 92.1 | 92.3 | 89.3 |
| Read-only source and colliding writable destination | 145.9 | 142.3 | 141.5 |
| Split runs, writable source | 117.7 | 120.0 | 120.1 |
| Split runs, read-only source | 120.6 | 122.0 | 120.2 |
| Split runs, copy | 188.4 | 180.1 | 187.1 |

For the repeated read-only source, window probes fell from 4,096 to one
per batch. The new code was faster in 15 of 18 groups versus the inlined
control. The split runs expire every grant after one iteration. The
split writable case regressed against the earlier owner. The copy case
uses source and destination four guest pages apart. These shared-host
diagnostics measure synthetic loops only.

### Synthetic checks

Use the checked Release build above with Unicorn checked RET support.
Build `cold_owner_test`, `cold_threads_test` and `cold_waits_test`. Run
`ctest --test-dir build -R '^(cpu|runtime)\.cold_(owner|threads|waits)$' --repeat until-fail:2`.
The signed fixtures check carry across DEC, cross-page accesses, revocation,
GPU handoff, the live vector and stack image against Unicorn, helper
cancellation, interrupted waits and worker retirement. A 260-dispatch
unlimited wait run had zero deadline reads and 260 entry bypasses. The
finite control had 260 reads and zero bypasses.

Use `PS5_EXPERIMENT_ARM_COLD=1` with `cold_owner_test --bench-ram` and
`cold_owner_test --bench`. In a separate generated fixture build with
`PS5_ARM_NATIVE_FIXTURE=ON` and `PS5_ARM_SERVICE_RESUME=ON` run
`native_service_resume_test --bench compiled`. The table reports nine
shared-host diagnostic medians after a warm-up. Service pairs alternated
order. Times include the fixture loop.

| Workload | Optimized | Cold |
|---|---:|---:|
| 1,000,003 dependent 8-byte RAM loads, thread CPU ns/load | 1.800 | 1.805 |
| 100,000 cosf continuations, elapsed ns/call | 43.29 | 60.73 |

The RAM comparison calls the optimized WindowCache and the cold range
helper on the same shuffled 4 KiB ring. A separate build with
`PS5_ARM_MEMORY_STATS=ON` recorded one proof and 1,000,002 reuses.
The median time in mapping queries divided by loop thread CPU was
0.00875%. This covers misses only. The range check stays in the loop.
The measurement excludes initialization, GPU traffic, other mappings
and game execution. It cannot establish the 2% gameplay goal.

Both service paths completed 100,000 native returns with result bits
`3f3d34b0`. Cold continuation took about 40% longer. The next experiment
should separate the repeated CALL and PLT decode cost from the live
operand checks. Keep the dynamic authorization and post-effect checks
on every call.

## Register loop promotion (#1129)

In the first-touch compiler a linked self-loop becomes eligible after
64 taken backedges. An epoch, PC and extent hint can skip sampling.
Both paths use a freshly decoded immutable loop. Up to seven guest
registers stay in volatile ARM registers between iterations. Every
exit spills the dirty values and the final arithmetic operands. The
original stop, charge and cancellation rules apply. Calls, memory
operations and services stay with the existing owner, including its
checked memory windows and scalar continuation. No grant escapes.

One lazy background QoS thread per session receives only copied guest
instructions (at most 240 bytes) and identifiers. It sleeps when idle.
Eight slots bound work in flight, including completed results. Duplicates
coalesce and pressure defers new submissions. The owner can still run
the baseline. On entry it takes at most one ready result, checks the
generation and extent, copies generated words to fresh MAP_JIT space,
synchronizes the instruction cache and publishes the replacement. Links
point at the stable record. The session reserves at most 256 KiB of its
existing slab for promotions. Reuse waits for a paused epoch change.
Shutdown stops and joins the worker before releasing the slab.

Run `cpu.cold_optimizer` and `cold_optimizer_test --benchmark`. The fixture
compares all GPRs, flags, PC and remaining charge, including budget cuts.
It also exercises an invalidated pending job across owner handoff, queue
saturation, two simultaneous sessions, cancellation and shutdown with
pending jobs. These shared-host Apple M3 Pro diagnostics used 31 alternating
pairs of 8,192 iterations. Times are thread CPU microseconds per warm
batch, reported as median / p95 / max.

| Loop | Linked baseline | Promoted |
|---|---:|---:|
| ADD, SUB, JNZ | 17.125 / 20.083 / 20.333 | 4.792 / 6.166 / 6.209 |
| 64-bit ADD, 32-bit XOR, SUB, JNZ | 19.334 / 24.083 / 24.084 | 7.000 / 8.833 / 8.875 |
| MOV to R8, DEC, JNZ | 19.500 / 20.417 / 24.541 | 5.917 / 6.250 / 6.291 |

Across those three `ARM_COLD_HOT` rows, peak owner submission and
publication wall times were 20.834 and 0.333 microseconds. Each added
80–108 bytes and cost 1.208–1.750 microseconds of worker CPU. Queue
delay reached 27.625 microseconds. `ARM_COLD` recorded zero checked
attempts in these cases. A single short visit might never recover
submission cost. Worker priority and queue pressure are the current
throttles. Application frame stalls and savings remain unqualified.
The existing `native_graph_emit.py` produces C++ requiring a toolchain
and linked symbols. Keep it offline until a multi-block emitter can
prove transfer, memory and service state with comparable bounded costs.

## Inspect loop eligibility (#1169)

The existing C8 observer (`PS5_EXPERIMENT_ARM_COLD=1` and
`PS5_ARM_COLD_CASE=cold` in the live process) adds three cumulative rows
per return. No new option or title-specific input is needed. For gameplay
subtract frame 1821 from 1940, field by field, excluding `frame`.

* `ARM_COLD_ADMISSION` counts decode outcomes per executable generation.
  Single-step variants stay separate. `transfer` covers calls, returns and
  indirect jumps. `interior` jumps into the same leaf. `backward` counts
  direct branches to or before the leaf start. Its `eligible` subset has
  the self-loop and local arithmetic flags required for C9 sampling.
  `hot` counts sites reaching 64 taken edges. `live_flags`, `other_condition`,
  `with_memory` and `with_vector` are overlapping traits of these hot sites.
* `ARM_COLD_SHAPES` partitions `hot`. At threshold, inspect at most eight
  previously decoded fallthrough leaves in the same generation. A direct
  self-loop may be eligible, lack locally defined flags or use another
  condition. One preceding leaf gives a `two_*` category. Longer chains
  ending at the branch count as `many`. Stop at a negative entry (`checked`),
  control transfer, unobserved or overlapping boundary (`unknown`) or the
  depth limit. These are structural candidates. The inspection makes no
  memory grant and cannot prove that every intervening leaf executed.
* `ARM_COLD_WEIGHT` counts taken edges by shape starting with edge 64.
  Its sum plus `warmup` equals `taken`. Compare hot eligible sites against
  `ARM_COLD_HOT` for queueing, declines, publications and optimized calls.
  Cache hints can bypass sampling. Checked attempts come from `ARM_COLD`.

Run `cpu.cold_admission` with a signed checked build, optionally adding
`PS5_ARM_MEMORY_STATS=ON` for grant counts. The synthetic 257-trip RAM
fixture executed two native leaves per trip with one proof and 256 reuses.
Adding LAHF between the load and arithmetic produced 257 checked attempts
and 257 proofs. Each case had 256 taken edges and 193 weighted edges.
Neither queued a job. The arithmetic control queued its first job on the
64th taken edge. Both trace modes matched Unicorn state. Promotion behavior
is unchanged. Gameplay attribution requires a new instrumented replay.

### Choose a cycle diagnostic (#1169)

Leave `PS5_ARM_COLD_CYCLES` and `PS5_ARM_COLD_GRANTS` unset for ordinary
C8 timing. This keeps the compiler, checked-form and admission ledgers.
For `PS5_ARM_COLD_CYCLES`, only the exact values
`sampled` and `full` select extra work, read once when constructing the
owner. Both require the existing C8 observer. Compare diagnostic runs
separately from performance runs.

With `PS5_ARM_COLD_CYCLES=sampled`, the owner updates one of 512 fixed
slots at each backward or self transition and samples every 61st such
transition. The key includes the exact source, destination and kind.
Only bucket counts are reported. A continuous-call exit, executable
change or checked dispatch with hidden interior steps separates histories.

* `ARM_COLD_RECURRENCE` gives total backward transitions and samples.
  `ARM_COLD_DISTANCE` groups the samples by `direct`, `call`, `ret`,
  `indirect`, `checked` or `service`. Subtract counts by kind between
  returns. An absent kind starts at zero.
* `self` and the `bytes*` buckets describe the backward span between
  entry PCs. A numbered bucket includes its upper endpoint and excludes
  the preceding endpoint. `farther` covers spans above 4,096 bytes.
* `unseen` means the slot has no entry in this continuous interval.
  `collision` means it contains a different edge. Otherwise the `gap*`
  buckets count dynamic steps since this edge last ran. For example,
  `gap16` covers 9–16 steps. `longer` covers more than 1,024 steps.
  One native leaf visit, checked retirement or inlined service transition
  counts as one step. A zero-work retry contributes none.
* `mixed` and `helper` count known gaps containing checked work or a service
  transition respectively. `stable` requires two consecutive equal gaps.
  `stable_native_long` also requires a current gap over eight steps with
  neither checked nor service work. These are leads for a deeper trace.
  Intervening paths may differ. Fixed-stride sampling can miss periodic
  edges and the bounded table can evict a prior observation.

For a signed Release build, run `cold_admission_test --trace --benchmark`
with `PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_PRIMARY=1 PS5_FEX_CONTINUOUS=1
PS5_FEX_PREFIX_POLLS=1 PS5_FEX_AOT_CACHE= PS5_FEX_MULTIBLOCK=1
PS5_FEX_LINK_REGIONS=1 PS5_FEX_FAST_GUARDS=1 PS5_FEX_BUDGETREG=1`.
Each scan visits nine distinct load leaves and one arithmetic branch
4,096 times. Calling-thread CPU time around Engine::run excludes one
warmup before 31 samples. Counts include warmup.

| Cycle mode in serial run order | Median µs | p95 µs |
|---|---:|---:|
| Off | 515.917 | 524.542 |
| Sampled | 533.125 | 538.333 |
| Full | 623.875 | 674.833 |
| Full | 617.375 | 639.458 |
| Sampled | 532.292 | 562.125 |
| Off | 508.292 | 562.625 |

Every run retired 1,572,864 instructions across 1,310,720 native visits.
The full trace marked all 131,040 backward transitions open. The sampler
placed all 2,148 samples in `gap16`. These costs are fixture-specific.

### Count completed direct edges (#1169)

With the observer and `PS5_ARM_COLD_CYCLES=full`, subtract the cumulative
`ARM_COLD_EDGES` and `ARM_COLD_EDGE_REJECT` rows at the two return boundaries.
The counters do not publish code, request promotions or change C9 policy.

* `pairs` counts a completed direct JMP or Jcc leaf A immediately followed
  by its actual completed native successor B in the same compiler run.
  The two bodies need not be contiguous. A bare branch or owner RAM copy
  still retires a leaf. A compressed self-loop contributes only its final
  exit. A checked attempt (including a retry), service, incomplete leaf,
  cancellation, owner return, PC discontinuity or text change breaks the
  sequence. A completed single-instruction retry is classified as `split`.
* `pairs = eligible + sum(reject counters)` excluding frame numbers.
  The first applicable rejection wins in printed order. Exclude single
  steps, self-loops, intersecting bodies, over 16 instructions combined,
  calls and indirect transfers, stack operations, vectors, LEA, elided
  branches, incoming flags (including DEC and CMOV), conditions beyond
  JE/JNE, other final flag writers (outside 32/64-bit ADD, SUB and logic)
  and RAM. The `ram_a`, `ram_b` and `ram_both` buckets therefore measure
  pairs passing every other structural check. They convey no permission
  to reuse a grant. Eligible edges partition into unconditional `jump`,
  conditional `taken` and `fallthrough`, using the committed flags.
* Each full observer keeps 4,096 direct-mapped slots. Only eligible pairs
  train. Keys compare the exact source PC, successor PC and text epoch.
  A same-epoch `collisions` replacement restarts training, which can miss
  hot visits and count a later threshold crossing again. A new epoch
  starts fresh even at identical addresses. Only aggregate counts leave
  the observer. No pointers, addresses or code bytes appear in the rows.
* `eligible = warmup + hot`. Visits 1–63 train, visit 64 increments both
  `reached` and `hot`. Later hot visits count one possible call saved
  (`removable`) unless A was just credited as B (`overlap`). Thus
  `hot = reached + removable + overlap`. The three `remove_*` fields
  partition `removable` by exit. This greedy count assumes immediate
  publication after training. It omits worker delay, capacity, side exits
  and the costs of checking cancellation and preserving state.

The signed `cpu.cold_admission` fixture checks a noncontiguous two-block
loop and its conditional exit against Unicorn. It also exercises owner
cuts, cancellation, a short budget, checked retries, colliding keys and
text replacement at the same addresses.

### Count adjacent fallthrough calls (#1169)

The same full observer measures consecutive completed fallthrough leaves.
For each `kind` subtract cumulative rows at the two return boundaries.
The observer reads only metadata for already retired operations. It does
not fetch guest data, request new grants or emit fused code.

`ARM_COLD_GROUP` gives three independent left-to-right partitions of
native invocations. Never add their savings. Start a fresh group before
exceeding eight leaves or 16 guest instructions. Only adjacent PCs in
one owner run can join. Branches (even when untaken), stack transfers,
repetitions, single steps and incomplete invocations count as `excluded`.
An elided branch or owner-side copy breaks adjacency without adding an
invocation. Checked work including retries, helper calls, discontinuities,
epoch changes, owner exits and snapshots also break adjacency.

* `all` counts structural opportunities, including address dependencies.
* `single` also requires the first RAM operand's actual grant to cover
  every subsequent byte with sufficient rights. Count cuts for range
  misses in `extent` and for a store requiring a write upgrade in `rights`.
  A new address can be in the same allocation yet outside this grant.
* `independent` adds `dependency` cuts when a prior leaf may write a later
  RAM base or index. Scalar register bodies and scalar load tails conservatively
  clobber all GPRs. Exclude incoming flags and owner-assisted unaligned
  inputs in `state`. This tests whether address inputs could be available
  on entry. Any future emitter must still check grants, maintain memory
  order and vector liveness, preserve flags and poll at every original cut.

For each policy, `one` through `eight` count disjoint groups by leaf count.
Weight each bin by its size and add `excluded` to reconcile with
`ARM_COLD_LINKS.invocations`. A group of N contributes N−1 to `removable`.
`cap` counts capacity cuts. Missing grant metadata fails closed and
increments `missing`, a subset of `excluded`. Only groups of two or more
contribute `charges` and the six scalar/vector operation counters. Classify
each leaf once by its RAM operation, if present, otherwise as register work
(including LEA). A load with register suffix counts as one load leaf.

`ARM_COLD_GROUP_MIX` partitions multi-leaf groups of `all` into no memory
(`registers`), one memory access (`one`), several covered by the first grant
(`shared`) and several requiring another range or rights check (`distinct`).
The last case cannot establish how many physical allocations were used.
`scalar`, `vector` and `mixed` partition groups. Other attributes overlap.
`mixed_ram` requires RAM access from both classes, `read_write` requires
both loads and stores and `alias` requires overlapping byte ranges with
at least one store. The signed `cpu.cold_admission` fixture checks these
distinctions, grant-slot collisions, pointer dependence, caps and cuts.

### Measure repeated paths (#1169)

With `PS5_ARM_COLD_CYCLES=full` the observer keeps the last 16 retired steps per owner.
One step is a complete native leaf, one checked instruction or an inlined
service transition (CALL and PLT jump). Emitted self-loops contribute their
actual iteration count without replaying them. The observer clears history
at an external service or other continuous-call exit, a text generation
change, a discontinuity or a checked dispatch with hidden interior edges.
No address, site identifier or instruction bytes appear in these rows.

At a backward or self edge, search the last eight steps for the nearest
visit to its destination. Confirm only two adjacent equal paths with the
same actual successors, step kinds, attributes and instruction counts.
Credit the second and subsequent laps. A step can receive credit once.
Longer cycles, alternate paths and overlapping rotations can be missed.
This measures a lower bound on repeated work. It makes no admission or
memory-safety decision.

* `ARM_COLD_CYCLES` reconciles `backward = open + unmatched + overlap + laps`.
  Open edges have no recent destination. Unmatched paths lack a matching
  first lap. Overlap would reuse previously credited steps. `events` counts
  all credited steps. `attempts = checked + zero + bulk` separates single
  retirements, zero-work attempts and multi-instruction checked dispatches.
  `to_checked`, `to_native` and `adjacent` count native-to-checked,
  checked-to-native and consecutive checked retirements. `helpers` counts
  committed inline CALL and PLT pairs, including declined helpers.
  `external` counts exits at a service.
* `ARM_COLD_CYCLE` partitions confirmed laps by `shape`. For a gameplay
  interval subtract frame 1821 from 1940 within each shape. Missing rows
  start at zero. Rank by `native` leaf visits and `charges` retired guest
  instructions. `runs` counts repeated sequences. `hot` counts laps from
  the 64th consecutive completion. Length bins count laps. `loads` and
  `branches` count native operations. Other attributes count laps with at
  least one matching obstacle, including `wide` above the 16-instruction cap.
  Compare `registers` and `lea` first, then `one_read` if a future design can
  retain full proofs for every iteration. Inspect `control`, `vector`,
  `live_flags`, `stores` and `checked` separately. A successful past read
  cannot authorize a future one.
* At frames 1, 1821 and 1940, `ARM_CHECKED_CYCLE_FORM` gives frame, family,
  width, address class, reason, calls, retirements and elapsed checked
  nanoseconds. Include retries only when the same instruction eventually
  retires in a credited lap. Use `checked_ns` only with `timed=1`.

In `cpu.cold_admission`, 65 independent backward jumps made a static edge
hot and contributed zero confirmed laps. A 257-trip RAM loop confirmed
255 repeats with 510 native visits, 193 after the warmup threshold. LAHF
produced 257 zero-work checked attempts and no confirmed laps. TEST AL,AL
retired 257 times under checked execution, including 255 in credited laps.
The test compares trace on and off against Unicorn and verifies the depth
bound, service cuts and retry accounting. With tracing off, four serial
`cold_load_tail_test --benchmark` runs per build showed median thread CPU
times of 204–209 µs before and 191–198 µs after instrumentation. The p95
ranges overlapped. This synthetic check found no slowdown with diagnostics
disabled. Traced runs include observation cost.

## Byte loads (#1165)

The cold owner now lowers `0F B6 /r` memory sources with 32- or 64-bit
destinations. The shared address decoder handles SIB, displacement and
RIP-relative addressing. Compute the address before assigning an aliased
destination. Borrow exactly one byte through the ordinary access path.
`LDARB W8,[X1]` clears the upper bits, including for REX.W, and leaves
flags untouched. An unavailable grant exits at the original PC. Segment
overrides stay checked.

Run `cpu.cold_movzx` for Unicorn parity, fault boundaries, truncated
instructions, rights changes, remapping, GPU watches and fences. To time
the same page scan, invoke `cold_movzx_test --bench` with
`PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_PRIMARY=1 PS5_FEX_CONTINUOUS=1
PS5_FEX_PREFIX_POLLS=1 PS5_FEX_AOT_CACHE=`. A signed Release fixture
with memory statistics enabled compared the previous owner against this
one on a shared Apple M3 Pro. Each process ran one warm-up and 31 timed
scans of 4,096 bytes. Times include the arithmetic and branch on each byte.

| Owner | First scan checked attempts | Median / p95 / max thread CPU µs |
|---|---:|---:|
| Before byte lowering | 4,097 | 380.875 / 392.333 / 397.541 |
| Native byte load | 0 | 69.292 / 72.125 / 77.208 |

The native scan used one proof and 4,095 reuses. The load stays in its own
leaf, so the two-block cycle still requires separate promotion work.
These synthetic results do not measure application startup or gameplay.

## Widening moves (#1165)

The first-touch owner extends register or memory bytes to 16, 32 or 64
bits and words to 32 or 64 bits for MOVSX and MOVZX. REX.W MOVSXD also
accepts a register source. A REX prefix suppresses AH through BH, even
when all its extension bits are clear. A 16-bit destination preserves
the other 48 bits. Every 32-bit destination clears the upper 32 bits.
Redundant prefixes and non-widening forms stay checked.

An ordinary register source folds extension into the bank load. For
example, MOVSX EAX,AH becomes `LDRSB W8,[X0,#1]` and `STR X8,[X0]`.
Promoted loops extract directly from resident registers and preserve
the last arithmetic flags. A memory load still needs its own leaf and
a grant for the exact input width. An unaligned word first proves both
bytes and then uses the existing copy and acquire fence.

Run `cpu.cold_widen` for direct bank checks, a cross-page GPU fence,
precise denial and Unicorn comparisons at every instruction cut.
`cpu.cold_optimizer` also tests an AH alias inside a promoted loop.
With the same settings as the byte scan, `cold_widen_test --bench`
sums 4,096 signed words plus a zero-extended byte per iteration.

Signed Release binaries with memory statistics used the same benchmark
object linked against the owner at `2424ca79` and the widened owner.
The shared-host comparison reversed launch order on the second pass.
Each process ran one warm-up and 31 timed scans. Values are thread CPU
microseconds per scan.

| Pass | Before median / p95 / max | Widened median / p95 / max |
|---|---:|---:|
| Before first | 915.709 / 959.084 / 978.250 | 75.625 / 76.750 / 78.375 |
| Widened first | 837.250 / 917.750 / 973.625 | 78.333 / 89.917 / 90.541 |

The first scan dropped from 12,290 checked attempts to zero. It retired
28,672 native instructions with two memory proofs and 4,094 grant reuses.
These numbers isolate an extension-heavy loop. Application impact still
requires matched frame captures.
