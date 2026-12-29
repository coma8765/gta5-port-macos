# Generated memory baseline (#1089)

## Frozen accounting

Count completed ordinary generated memory operands in the optimized
combined runtime. Freeze eligibility before changing lowering. Include
all four `ARM_ACCESS` classes, even first observations, changing pointers,
unaligned successes and unclassified sites. This intentionally gives
the same conservative denominator for eligible and all **observed**
accesses. No successful class can be removed later to raise coverage.
Report refusals separately, since they transfer to recovery without
completing that payload. These counters do not observe instruction fetch,
FEX fallback, service internals, GPU work or register spills. They cannot
establish a fraction of every guest memory operation across all engines.

Use `ARM_MEMORY.direct_hits` as the baseline count of completed direct
operands through prechecked ranges. This includes prior fusion. Never
credit it as new savings. Count the original admission of a fused group
once, regardless of payload count. `ARM_PROVEN` is nested in affine.
Divide its payloads by successful probes for accesses per admitted span.
Stack single, grouped and probe counts are checks, not operand counts.
Keep fixed-page specialization out of both diagnostics. Its scored
coverage must be measured separately.

## Reproduction

1. Follow the [combined header procedure](arm-native.md) with a disjoint
   training trace ending at 1821. Keep the same input, route, image,
   compiler, block cut and service options. Regenerate headers to enable
   site annotations. Old headers can leave arbitrary traffic unclassified.
2. Build signed Release runners with service resume enabled. For counters
   use `PS5_ARM_MEMORY_STATS=ON`. For independent sampling use
   `PS5_ARM_PC_SAMPLE=ON` and `PS5_ARM_MEMORY_SAMPLE=ON` instead. Both
   exclude fixed pages and window replay. Keep runtime and native enabled,
   the direct-memory experiment unset and frame lag one. Enable frame
   digests for differential checking. Neither runner is suitable for
   throughput scoring.
3. Launch twice per build in fresh private directories. Compare all 1,940
   frame identities, output files, terminal state, guest charges, runs,
   budgets, services and available frame digests to checked execution.
   Require completed GPU work and a drained final return.
4. Run `python3 tools/arm_inventory.py stderr.log` on each counter log.
   Keep the preceding return for cumulative counters. The default window
   is 1822–1940 inclusive. Never add subsets, lookup counts or timer
   intervals to payloads. The timers include their own overhead and
   preemption. They do not measure removable CPU time.
5. For [seeded sampling](../../experiments/live/arm_pc_sample.md), set
   `PS5_ARM_PC_SAMPLE=1822:1940` in the environment and vary
   `PS5_ARM_PC_ACTIVE_SEED`. Match the exact binary UUID. Classify only
   isolated window and address helpers as checks. Keep generated bodies
   mixed and ambiguous shared services unknown. Retain unresolved samples
   and gaps when interpreting the active-thread bound.

## Counter interpretation

`ARM_DYNAMIC frame kind accesses validations refills denials bytes`
partitions only the arbitrary row. Indexed operands take precedence over
fixed and stack bases. Replacing identifies scalar MOV-family loads whose
destination aliases the base. Among remaining tagged sites, first means
no prior success this frame, object means the same effective address as
the previous success at this instruction, changing means a different
address. An address match never proves stable allocation identity or
permission. Other includes untagged accesses.

`ARM_GRAPH_ACCESS frame ordinal kind accesses bytes` is the successful
graph subset of these rows. Ordinals start at one in emission order and
are comparable only for the same plan. Rank graph and class pairs by
payload count. A hot pair is a candidate for study, not proof of speedup.

## Animal Well baseline

The generated plan used 16,000 ranked blocks, supplemental startup shapes
and 12 graphs containing 517 nodes. Removing the 34,972 conditional marker
blocks restored the control header byte for byte. Apple Clang preprocessing
without statistics produced identical output. The separate sampling runner
and an optimized non-statistics graph object contained no new counter
symbols or diagnostic rows. No new clock runs in the production path.

The two signed owner profiles used the same 119 held-out returns including
the drain. Estimated check share divides identifiable address helper weight
by check, work and mixed native weight. Gaps are relative to total owner CPU.

| Seed | Samples | Accepted pairs | Check ms per return | Check share | Gap |
| --- | ---: | ---: | ---: | ---: | ---: |
| 7193 | 99,166 | 32,587 | 4.09 | 13.20% | 42.43% |
| 8219 | 88,588 | 30,667 | 3.98 | 13.63% | 41.08% |

These measurements include sampler perturbation and substantial scheduling
gaps under shared load. Neither seed resolves worker costs or the upper
bound on validation time across active threads. Charging mixed and unknown
time to validation reaches 100% on the worst frame. The separate 2% target
remains open. No CPU or adjusted host delta applies to this observational
stage. Keep the diagnostic tooling and leave production execution unchanged.

Both signed statistics runs reconciled every frame. All four diagnostic
runs matched checked terminal state, 1,940 frame identities, 15 files,
137 available digests, guest charges, budgets and services. Physical
dispatches and FP helper counts matched the earlier compiled-service
control. Adding its 4,223,895 completed scalar calls to physical dispatches
recovered checked logical quanta at every return. All final frames drained.
The statistics runs also included the parallel arena activity counters.

Both runs returned identical non-time totals for frames 1822–1940.
**1,917,617,391 direct hits / 2,156,787,680 operands = 88.91%** for
both denominators above. There were 445,023,816 validations and 2,142
denials. The bottom eight rows partition arbitrary.

| Class | Payloads | Bytes | Checks | Refills | Denials |
| --- | ---: | ---: | ---: | ---: | ---: |
| affine | 62,175,943 | 262,820,886 | 29,951,634 | 74,799 | 0 |
| arbitrary | 168,446,324 | 1,009,206,724 | 168,448,466 | 667,139 | 2,142 |
| fixed | 69,953,916 | 541,906,100 | 69,953,916 | 33,118 | 0 |
| stack | 1,856,211,497 | 11,982,327,313 | 176,669,800 | 1,033 | 0 |
| changing | 14,785,783 | 97,976,218 | 14,787,211 | 153,693 | 1,428 |
| first | 192,587 | 962,446 | 192,587 | 8,713 | 0 |
| fixed | 11,702,682 | 89,802,552 | 11,703,158 | 72,873 | 476 |
| indexed | 28,813,771 | 72,475,056 | 28,813,771 | 172,191 | 0 |
| object | 12,321,145 | 46,528,650 | 12,321,145 | 83,538 | 0 |
| other | 79,730 | 637,840 | 79,730 | 0 | 0 |
| replacing | 99,393,022 | 693,573,170 | 99,393,260 | 175,649 | 238 |
| stack | 1,157,604 | 7,250,792 | 1,157,604 | 482 | 0 |

The two hottest graph and class pairs were base-replacing loads in
graphs 1 and 2 with 45,300,869 and 12,582,703 accesses respectively.
Graph 1 accounted for 362,406,952 such bytes, all eight-byte loads.
It also had 5,740,084 repeated-address observations. Graphs 6 and 7
each performed about 8.36 million indexed byte accesses. Study pointer
chains separately from stable reuse. Fixed generic traffic still needs
a read and rights filter before specialization.

Existing affine proofs handled 53,067,150 operands in 26,184,165
successful admissions (2.027 per proof, zero refusals). Stack checks
comprised 41,104,957 single checks, 46,901,363 fused checks and
88,620,878 probes. Another 42,602 stack validations occurred outside
those paths. Stack lookup had 173,398,011 hits. The 778,395 mapping
fills include 2,306 outside classified queries. There were 206,441
region searches. Neither is additional payload traffic.

Mean instrumented validation elapsed time was 47.17 and 46.60 ms per
return, with 6.58 and 6.27 µs of separately measured invalidation.
Both runs installed and released 119 GPU fences covering 30,464 range
records, with zero map, unmap, rollback, protection or read-watch updates
in the held-out window. These diagnostic times include clock overhead.
