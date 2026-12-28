# ARM arena feasibility (#1093)

## Reproduction

Build the diagnostic runner with `PS5_ARM_MEMORY_STATS=ON` and a generated
offset program. Follow the [memory counter procedure](arm-native.md).
Compare both `ARM_ARENA` strategies on the same paused owner. Round 0
means first attempt per snapshot, round 1 immediate repeat. macOS may
reuse address space. Neither round forces cold physical memory.
The monotonic timer covers reservation only. Process RSS includes
concurrent activity and excludes kernel bookkeeping. A failure reports
the OS error or `EOVERFLOW` for an unrepresentable object. No fixed
address is requested, so conflicts are observed only as inability to
reserve a suitable free interval.

Run `cpu.fex_arena` for a sparse synthetic control. Ten fresh processes
on Apple silicon with 16 KiB host pages each held two 16 KiB allocations
separated by 1 TiB between starts. Median first/repeat reservation time
was 1,428/1,262 µs contiguous and 5.71/2.48 µs segmented. The largest
observed RSS increase during reservation was zero. All reservations
were released. A third allocation beyond the signed pointer difference
limit forced contiguous refusal in both rounds and all three bounded
reservations succeeded. The fixture checks backing identity, contents,
mixed permissions, fences and partial unmap/remap after probing.

## Animal Well on Apple silicon

Both signed counter replays had the same geometry at first validated
dispatch. The 22 spans mapped 80.10 MiB in an approximately 2 GiB
extent (1,967.84 MiB of holes). Of 5,130 occupied 16 KiB host pages,
six were partial, two spanned multiple regions and zero mixed rights.
There were no GPU-only pages at this point. These categories can
overlap. At least 99.84% of occupied pages passed these geometry checks
alone. This gives no authority to access any of them.

| Strategy | First attempt, µs (runs A / B) | Repeat, µs (A / B) |
|---|---:|---:|
| Contiguous | 5.000 / 5.541 | 2.042 / 2.167 |
| 22 simultaneous segments | 7.916 / 8.334 | 7.042 / 7.083 |

All eight trials succeeded with zero observed RSS delta and no
reservation conflicts. All 92 reservations were released. By the first
frame the owner had already recorded 640 maps and 161 protection
changes. Never size a permanent reservation from the earlier snapshot.

Both full replays matched reference work across 1,940 frames, 15 output
files and 137 available digests. There were no further mappings,
unmaps, rollbacks or protection changes after frame 1. Across returns
1822–1940, each replay had 119 write fence installations, 119 releases,
30,464 write range entries including repeats and zero read watch updates.
For these returns the #1089 counter inventory recorded 142,992,576
indexed, changing or base-replacing operands out of 2,156,787,680
successful accesses (6.63%). This is an upper bound on the opportunity
within those classes. Aggregate counts cannot establish which of these
touched uniform, unfenced pages.

## Mapping decision

A supplemental 64-frame run added a second probe at frame 1, after
startup allocations. The same extent held 640 spans (564.60 MiB mapped,
1483.34 MiB holes). Of 36,150 occupied host pages, 38 were partial,
18 split and none mixed. There were zero GPU-only pages. Contiguous
reservation took 7.042/1.958 µs first/repeat versus 323.875/289.958 µs
for 640 segments. All 1,282 reservations at this snapshot were released
with no conflicts or observed RSS increase.

Proceed with a contiguous reservation prototype in #1094 for this
bounded low domain. Reserve before publishing any shared storage.
Choose the extent from the runtime layout with checked rounding.
If the interval is unavailable or a later allocation exceeds it,
retain the current bounded backing and use a checked per-allocation
base plus offset. Do not move live allocations to grow the domain.
Keep direct payloads disabled until ownership and revocation tests
pass. These diagnostics establish VA availability only.

## Constraints on shared backing

* `map_region` creates a fresh allocation for every new range and rejects
  overlaps. Unmap can retain disjoint slices of one allocation. There are
  zero overlapping byte aliases created by these two operations. A host
  borrow or a Metal lease can still alias the same bytes. Preserve the
  original owner and generation for every lease, with no mutable mirror.
  Reject unresolved aliases and never replace an address held by a consumer.
* For a domain starting at `start` below 2⁴⁷, cap `length` at
  `2⁴⁷ - start`. Require nonzero width, `width <= length`,
  `address >= start` and `address - start <= length - width` before
  forming a host pointer within the allocation. Prove the entire range,
  including any intermediate index arithmetic, against live rights.
  Guest pointer values stay unchanged. Revalidate a pointer loaded from
  memory even when it overwrites its own base register.
* Exclude holes, code, mixed or split pages, unsupported alignment,
  pending writes and read watches. A failed proof retries the checked
  operation at its original PC with committed stores intact. Revoke
  grants at ownership, protection, detach, rollback and GPU transitions
  before resuming execution. Never grant an entire host page solely
  because one guest subpage was accessible.
* Compare compiler-managed bases with a saved callee-preserved register
  such as X28. Preserve the Darwin ABI, leave X18 reserved and measure
  spills and calls on the generated path before dedicating a register.
  No probe enables dynamic dereferences. CPU and adjusted host deltas
  need separate scored builds after the permission and lifetime gates.

## Shared backing prototype (#1094)

With the generated native runtime enabled, set
`PS5_EXPERIMENT_ARM_DIRECT_MEMORY=1` before engine creation. Only the
exact value `1` opts in. The control leaves it unset. This stage changes
placement only. Generated memory operations still go through existing
rights, bounds and GPU checks.

The owner reserves the low 2 GiB domain before installing guest mappings.
The initial implementation admitted R or RW allocations fully within
the domain with host-page-aligned start and size. The immediate-access
experiment below extends that geometry. Each claim activates pages with
`mprotect`. Host RW lets trusted loaders and consumers share the original
allocation. Guest access remains governed by the narrower software rights.
No executable or device-only mapping is admitted. There is no fixed
replacement mapping and no second mutable copy. Missing reservations,
unsupported layouts, pinned slots and activation failures fall back to
ordinary anonymous storage.

The allocation retains the reservation through the last region slice or
GPU lease. Reusing a guest address while a consumer still holds an old
allocation gives the new mapping distinct storage. Final release revokes
host access and marks the slot dirty. Reclamation is advisory, so a
subsequent claim zeros all retired pages before publication. A failed
protection rollback quarantines the slot. Only claim and final release
take the arena lock. Unicorn layout bookkeeping is staged before backend
installation and discarded on failure.

Run `cpu.fex_arena`, `cpu.fex_memory`, `cpu.fex_unmap` and the corresponding
continuous FEX tests, then `cpu.native_moves` in a generated fixture build.
The fixture matched Unicorn in all 76 arena cases (37 native and 39 guard
exits), including service reads after a GPU lease write and comparisons
of GPU-visible bytes after execution. The tests also cover a forced
activation denial on a private retired slot, failed Unicorn installation,
mapping budget exhaustion, failed detach, stale grants, pinned remap,
rollback and a lease that outlives its engine.

A separate local failure-injection fixture rejected reservation metadata,
the anonymous reservation, map bookkeeping, allocation metadata and page
flags one allocation at a time. Each failure left zero published bytes and
allowed a subsequent map. In ten fresh synthetic runs, installing 640
adjacent 1 MiB RW mappings without touching payloads took median 452 µs
on ordinary backing and 400 µs in the arena, plus 25 µs for reservation
and metadata (144 KiB median process RSS increase). Ordinary placement
ran first each time. These startup diagnostics do not establish a gameplay
speedup.

In a memory statistics build, `ARM_BACKING` at frame 1 reports reservation
success and time including metadata, process RSS before/after reservation
and at the frame, admitted maps and bytes, eligible claim failures and
total fallback maps. Failures are a subset of fallbacks. Counts describe
successful mapping operations, including any subsequently rolled back.

A signed Animal Well diagnostic with the switch on reserved the domain
in 11.542 µs. Process RSS measured 293.80 MiB both before and immediately
after reservation, then 824.64 MiB at frame 1 including all startup work.
At that point 600 of 640 maps used the arena, covering 513.83 MiB
(91.01% of mapped bytes). The other 40 used ordinary backing and zero
eligible claims failed. This fraction measures allocation placement only.
The 1,940-frame lag-one run matched reference work, 15 files and 137
available digests. Across returns 1822–1940 the inventory matched all
2,156,787,680 accesses with unchanged direct hits and validation counts.
Keep placement opt-in for permission experiments. This unscored run
does not measure paired CPU or adjusted host deltas.

## Permission and publication contract (#1095)

The primary generated runtime requires checked GPU pages for arena
admission. Turning those pages off leaves all storage on the checked
path. A 16 KiB host uses 131,072 one-byte tags for the low 2 GiB
reservation. Other host page sizes decline direct access. Only an entire
host page within one arena-backed region can receive a tag, and all four
guest pages must agree on R or RW. Protection changes recompute every
touched tag. Detach and rollback clear rights before the allocation
can be reused. Holes, subpage remaps, mixed rights, GPU-only data,
executable ranges and ordinary fallback allocations all refuse.

Use `memory.arena_access<Write>(address, width)` for one immediate
operation on the exclusive CPU owner. It checks the complete operand
inside one page before forming the pointer. Debug builds independently
resolve the pointer through the region map. Never save it across a
callback, service, side exit or ownership transfer. The emitter must
check instruction-specific alignment and address arithmetic, preserve
the guest address, and retry any refusal through the existing checked
operation at the same PC. No earlier store may be repeated. This stage
does not change emitted loads and stores.

Read watches and submission fences have separate denial bits. Even a
partial overlap or a pending virtual ticket revokes direct access to the
whole affected page. Refusal lets the existing byte-range checks handle
nonconflicts, read/read overlap and ticket polls without a global join.
The owner replaces ranges only while guest execution is paused. Worker
handoffs transfer exclusive access through the existing ready/done
semaphores. A consumer dropping its last GPU lease on a different thread
changes allocation occupancy only.

During retirement, the CPU owner removes the pending fence to let the
trusted publication callback write results. The guest remains paused.
If a worker requested retirement, `Worker::on_owner` parks it until the
callback returns. The callback may materialize or publish GPU data and
commit metadata. It must never dispatch guest code. Guest execution
resumes only after successful publication, with the current rights
and any remaining watch bits. Failure poisons the engine.

`cpu.fex_arena` exercises width and domain boundaries, mixed rights,
cross-page watches, ticket overlap, release ordering, worker handoff,
retired leases racing remaps and repeated permission changes. It passed
with debug pointer assertions and UBSan. A separate local fixture using
seed 1095 compared 640,000 reads and writes against independent guest
page checks through 10,000 protection, watch and fence transitions.
All 263,844 admissions and 376,156 refusals agreed.

In a statistics build `ARM_RIGHTS sequence cumulative_ns` measures marking
and clearing the watch and fence bits. Difference successive returns.
This interval is already inside `ARM_CHECK_NS` invalidation. Do not add
them. Track mapping churn independently with `ARM_ARENA_ACTIVITY`.

The signed lag-one permissions replay matched #1094 on 1,940 identities,
15 files, 137 digests, dispatch and ticket order, and all non-timing
inventory fields. Returns 1822–1940 included 119 fence installs and
releases and no map, unmap, protection or watch changes. Rights marking
averaged 2.24 µs per return (13.67 µs peak), within 8.51 µs mean total
invalidation versus 5.74 µs previously. Join through retirement averaged
21.70 ms versus 64.56 ms, including both final waits in the last return
(36.36 versus 112.72 ms). Both drained completely. Background work
differed across these diagnostic runs. Use these waits to verify
accounting only. Evaluate promotion together with the actual lowering.

## Immediate native accesses (#1096)

Use the existing `PS5_EXPERIMENT_ARM_DIRECT_MEMORY=1` opt-in. The runtime
only reserves the arena for native primary execution with checked GPU
pages. Its rights table authorizes ordinary data on the eligible host.
Leave the switch unset for the checked window and fixed-read control.

For aligned data mappings of at least one host page, the arena can
claim a rounded final page. Only complete 16 KiB pages can receive
arena grants. The checked path handles the final guest pages, and
padding remains outside the guest mapping.

A separate read grant can cover one private 4 KiB allocation. The
first read-only single-page mapping starting off a 16 KiB boundary
within the low domain occupies this slot until rollback or detach.
The grant borrows the existing allocation without copying or remapping.
Only one intact guest page with a unique owner and no pending watch
or fence qualifies. No part of a larger, split or writable mapping can
qualify. A guest-page match and exact width check bound each read.
Writes always use the original checked path for this segment.

The engine revokes the private pointer before detach, permission
changes, lease publication and range replacement. Failed detach restores
eligibility. After a protection or GPU range transition it resolves
the candidate guest address again and checks the current owner,
permissions, watches and fences. A lease holder may keep detached
storage alive. A new map always uses its own backing and grant.

After calculating the guest effective address with the existing
instruction semantics, the generated owner tries an immediate arena
grant on an arbitrary scalar or vector operand or an uncached fixed
read. It checks the resulting unsigned address against the 2 GiB
domain before indexing the table. The complete nonzero width must fit
the remaining bytes of one 16 KiB granule. An arena tag of 4 or 6
permits reads. Only 6 permits writes. A read refused by the table
can try the private segment. The native pointer is formed after all
checks. Guest alignment restrictions still apply. A self-replacing
load produces an untrusted guest value for the next operation.

Any refusal tries the original checked access at the same guest
instruction, including valid unaligned crossings and ordinary mappings
outside the domain. This takes no signals and installs no mappings.
An actual fault retains the committed prefix and recovery state.
Immediate grants cannot populate reusable stack, affine or fixed-page
proofs. Those and the original precise span retries retain their existing
paths. The arena pointer is never saved across an operation or callback.

### Coverage

With memory statistics enabled, retain the [inventory](arm-inventory.md)
denominator and use `tools/arm_inventory.py` on the diagnostic log.
`ARM_ARENA_ACCESS frame kind attempts hits bytes` partitions immediate
queries by the eight dynamic kinds plus `literal`, the specialized
uncached fixed-read path. `ARM_ARENA_GRAPH frame ordinal kind hits bytes`
counts the dynamic subset in generated graphs. Both are subsets of the
existing payload totals. Rows are zero when the arena was not requested.

Subtract hits from attempts for arena refusals, including operations that
later succeed through the checked path. A refusal is not a guest fault.
A successful arena operand adds one to `ARM_MEMORY.direct_hits`. Divide
that field by the sum of the four `ARM_ACCESS` payload counts for direct
coverage. Do not add the arena hits again. Each outer validation includes
the arena check and any nested fallback once. The counts do not establish
a time bound on active guest threads.

### Synthetic checks and register choice

In a fixture build (`PS5_ARM_NATIVE_FIXTURE=ON`), build and run
`cpu.native_dynamic`, `cpu.native_memory_stats` and `cpu.fex_arena`.
The synthetic owner graph chases 64 permuted links across two allocations,
copies indexed bytes and reads a fixed address. All 256 operands used
immediate grants on the 16 KiB host, with zero window probes. The
window control matched registers, flags, output, exact PC and charges.
Cases include short budgets, domain escape, holes, a valid granule
crossing, a last-byte overrun, aliases, page protection and remapping.
A pending GPU ticket on the last load preserved the preceding byte
store. Debug and Release diagnostic tests passed twice, as did local
uninstrumented Release and UBSan versions of the synthetic case.

Apple Clang 21 compiled the same generated owner graph at `-O3` without
diagnostics or profile feedback. The control used the preceding checked
implementation. In a separate assembly-only copy the arena base was
constrained to X28 at each use with a local register variable and an
empty inline-assembly read/write constraint. This tests register pressure
without keeping the base live across a callback. Counts cover the whole
entry function including recovery code.

| Variant | Instruction bytes | SP-relative instructions | Call sites |
| --- | ---: | ---: | ---: |
| Checked control | 1,488 | 8 | 4 |
| Compiler-managed base | 1,864 | 7 | 4 |
| X28 at use | 1,516 | 9 | 4 |

The compiler-managed entry inlines both dynamic reads. Its four calls
are fallback refills. The admitted path uses native LDR, LDRB and
STRB instructions and makes no mapping changes. Constraining X28
moves the two reads into an out-of-line `Machine::read` helper called
even on success. That helper saves and restores X28 and adds 328 bytes,
bringing the X28 total to 1,844 bytes. Keep the compiler-managed base
to avoid those calls. The SP-relative counts include stack traffic
beyond spills and cannot predict gameplay speedup.

Release and UBSan arena tests covered the rounded claim, private-page
bounds, neighboring storage, protection changes, overlapping watches
and fences, failed detach, remapping under a retained lease and rollback.
Release tests for the generated owner and access counters also passed.

### Replay and coverage

The aligned allocation variant admitted 121,861,645 of 238,402,382
immediate attempts. A failed grant transferred to the original path.
There were 116,540,737 refusals, including checked failures. The original
2,142 checked denials stayed unchanged. Direct hits rose to 2,039,479,036
of 2,156,787,680 completed payloads (94.56%). Each immediate attempt
still performs one domain, width and rights check. Counting the outer
queries once gives 445,023,816 validations, unchanged. Mean instrumented
invalidation took 9.59 µs per return.

| Class | Direct payloads | Attempts |
| --- | ---: | ---: |
| Changing | 8,385,649 | 14,787,211 |
| First | 144,353 | 192,587 |
| Fixed | 8,458,600 | 11,703,158 |
| Indexed | 14,032,748 | 28,813,771 |
| Literal | 58,072,305 | 69,953,916 |
| Object | 10,143,443 | 12,321,145 |
| Other | 39,865 | 79,730 |
| Replacing | 21,427,078 | 99,393,260 |
| Stack | 1,157,604 | 1,157,604 |

Only 6,444,798 of the 45,300,869 replacing loads in the hottest graph
used the arena. The literal row measures uncached diagnostics. Existing
graph page reads remain enabled in the timing runs. Neither conversion
rate nor timing savings can be inferred for those cached reads.

Two independent owner PC profiles matched the reference frames, work,
terminal state, files and digests. Use the [inventory](arm-inventory.md)
classification with the isolated arena helper also counted as a check.

| Seed | Samples | Accepted pairs | Check share | Owner gap |
| --- | ---: | ---: | ---: | ---: |
| 7193 | 87,445 | 37,323 | 14.50% | 38.00% |
| 8219 | 99,477 | 41,951 | 15.39% | 26.75% |

Neither met the 2% diagnostic goal. Mixed bodies, gaps and unmeasured
worker costs leave the active-thread upper bound unresolved.

### Follow-up experiments

The original low-domain allocator declined an entire range for a partial
last host page. Claiming rounded storage and granting only complete pages
added two allocations without widening guest bounds. This lifted direct
hits to 2,090,973,444 (96.95%) and covered all 28,813,771 indexed
accesses. Separately admitting 16 displaced allocations or short aligned
allocations did not add any further direct hits. Drop the extra geometry
and tag logic. Three launches whose source metadata changed were
discarded and repeated using a private file verified against the pinned
SHA-256. No integrity check was disabled.

Of the remaining successful replacing loads, 64,636,197 used one
unaligned read-only guest page and 9,282 crossed a host page boundary.
None of these successful fallback loads were attributable to GPU fences.

### Bounded read-only segment

Keep at most one live grant for an entire private read-only guest page
and compare its page number on a read miss. This variant reached
2,156,006,802 direct completions among 2,156,787,680 observed payloads
(99.964%). The 238,402,382 immediate attempts included 238,389,411
direct payloads and 12,971 refusals. Of the refusals 2,142 transferred
to checked recovery without an immediate payload. The read-only segment
and arena covered 99,383,740 of 99,393,022 successful replacing loads
and 45,296,585 of 45,300,869 in the hottest graph. Mean instrumented
invalidation was 9.43 µs per return.

All 23 graph, memory, thread, service and GPU tests passed twice.
Independent sampling replays matched the same identities, work and
137 digests. Identifiable helpers accounted for 14.83% of sampled
generated weight with seed 7193 and 14.56% with seed 8219. Owner gaps
were 5.82% and 11.02% respectively. This misses the diagnostic target
even before attributing ambiguous operations or measuring worker costs.

### Timing decision

The original read-only grant regressed both orders. The final trial
checked the one-page range before indexing the page table, inlined the
generic immediate read entry and trained the shared binary on equal
weights of both settings. This comparison cannot isolate the individual
effects of profile feedback and inlining. Both training launches used
1813–1820 and verified 1,820 returns. The independent memory inventory
still gave 99.964% coverage, with 8.07 µs mean instrumented invalidation.
The final two sampling runs without PGO gave helper shares of
15.25% and 15.33%, owner gaps of 1.31% and 2.49%, and 41,525 and 41,489
eligible pairs. These samples leave mixed code and scheduling
uncertainty unresolved for the active-thread bound.

All 23 compatibility tests passed twice. Both signed Release replays
matched the checked outputs, service and logical work, and 137 digests.
Release diagnostic compilation was 6.32 ms initially and at most
0.153 ms later. No sampled trial justifies default enablement.


### Comparison protocol

Use the combined ARM runtime, service resume, scratch storage and lag one
from the [inventory](arm-inventory.md). Keep the control optimized.
Train Clang on the earlier 1813–1820 window with the candidate switch
unset except for the equal-weight trial and verify all 1,820 training returns. Use one signed Release binary
with graph fixed pages for both modes. A leaves the switch unset. B sets
`PS5_EXPERIMENT_ARM_DIRECT_MEMORY=1`. Compare fresh A/B/B/A processes in
an exclusive host session. Include all returns 1822–1940 and both final
waits. The CPU upper bound includes unclassified execution costs.
Adjusted host deducts only verified blocked GPU execution. Times are in
milliseconds. Counts are out of 119 per run.

Separate statistics and Release digest replays matched 1,940 identities,
15 outputs, 137 available digests, guest work, service and scheduling
counts, terminal state and final drain. The [same reconciliation](arm-inventory.md)
accounts for compiled scalar calls. Neither diagnostic run enters the
timing table.

#### Short aligned allocations

| Run | CPU mean | p50 | p95 | Max | Host mean | p50 | p95 | Max | CPU ≤10 | Host ≤16 | Both |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| A1 | 17.243 | 16.142 | 22.771 | 34.741 | 27.406 | 25.696 | 36.171 | 58.628 | 0 | 0 | 0 |
| B1 | 18.354 | 17.269 | 27.532 | 31.831 | 28.163 | 26.389 | 41.924 | 47.268 | 0 | 0 | 0 |
| B2 | 17.107 | 17.072 | 17.698 | 18.598 | 25.883 | 25.764 | 26.990 | 30.055 | 0 | 0 | 0 |
| A2 | 16.682 | 16.404 | 18.817 | 20.646 | 26.420 | 25.985 | 30.020 | 32.123 | 0 | 0 | 0 |

B minus A in the forward and reverse pairs respectively gave
CPU changes of +1.111 and +0.425 ms and adjusted host changes
of +0.758 and -0.537 ms.

#### Read-only segment

| Run | CPU mean | p50 | p95 | Max | Host mean | p50 | p95 | Max | CPU ≤10 | Host ≤16 | Both |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| A1 | 15.160 | 15.033 | 15.809 | 21.255 | 23.833 | 23.525 | 26.122 | 33.293 | 0 | 0 | 0 |
| B1 | 16.496 | 16.320 | 16.756 | 33.037 | 25.279 | 25.009 | 26.098 | 45.994 | 0 | 0 | 0 |
| B2 | 16.442 | 16.326 | 16.788 | 26.397 | 25.188 | 25.039 | 25.782 | 35.063 | 0 | 0 | 0 |
| A2 | 14.982 | 14.943 | 15.594 | 16.188 | 23.517 | 23.372 | 24.767 | 27.449 | 0 | 0 | 0 |

B minus A in the forward and reverse pairs respectively gave
CPU changes of +1.336 and +1.460 ms and adjusted host changes
of +1.447 and +1.671 ms.

#### Read-only segment with balanced training

| Run | CPU mean | p50 | p95 | Max | Host mean | p50 | p95 | Max | CPU ≤10 | Host ≤16 | Both |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| A1 | 16.188 | 15.841 | 19.425 | 25.189 | 25.588 | 25.040 | 30.843 | 37.372 | 0 | 0 | 0 |
| B1 | 16.011 | 14.942 | 25.167 | 34.195 | 25.475 | 23.730 | 34.845 | 61.237 | 0 | 0 | 0 |
| B2 | 15.280 | 14.991 | 16.796 | 22.330 | 24.485 | 23.937 | 27.603 | 34.024 | 0 | 0 | 0 |
| A2 | 15.713 | 15.146 | 17.743 | 39.225 | 24.776 | 23.764 | 30.470 | 58.004 | 0 | 0 | 0 |

B minus A in the forward and reverse pairs respectively gave
CPU changes of -0.176 and -0.432 ms and adjusted host changes
of -0.113 and -0.291 ms.

Keep the final candidate for integration only. CPU and adjusted host
means improved in both orders, although the first treatment run had
a worse CPU p95 and maximum. No return in the final pairs met both
deadlines. These isolated trials precede the combined replay with the
newer ARM dispatcher and ordinary fixed reads.
