# Stack and frame admission (#1091)

The trial at `d7a3d054` was rejected after paired gameplay. This document describes the tested prototype.

The combined generator already groups implicit PUSH, POP, CALL and RET
with explicit RSP accesses. Each owner dispatch starts with empty stack
grants. The first query obtains the checked writable interval of the
current mapping and narrows it for protection or GPU restrictions. The
compiler tracks the signed displacement from entry RSP across compatible
edges and admits the complete region footprint. It never derives a host
pointer by treating a guest RSP as the Darwin stack pointer. POP and RET
still load the current bytes. A pivot or an unknown write forces a new
proof. Resuming a thread or crossing a service boundary cannot borrow an
old stack grant.

The experiment adds the prefix needed when a predecessor establishes RBP
from RSP and the destination footprint extends below the existing grant.
Only intervals ending within that grant and at most 1 KiB in total are
candidates. Propagate the largest prefix backward to every possible source
of the pointer, including external roots and loop refreshes. Rebase the
admitted pointer to its original anchor. Each selected edge can then derive
the frame by a constant subtraction within the same allocation. Underflow
or denied admission resumes ordinary checked execution before any guest
effect at the refresh. There is no additional payload validation.

In the combined training plan five edges across three of the twelve graphs
qualified. The baseline already derived 20 frame bindings. The maximum
new combined interval was 568 bytes. Training weights serve only to locate
opportunities. The coverage denominator comes from the frozen inventory.

## Fixture

The new four-block test pushes the old frame pointer, creates a frame,
stores and reads a value below it and restores the old pointer. Compare
with checked execution at every budget cut and cancellation point, with
a fence, a lower guard and cross-page permissions. The admitted path
performs one admission. The graph, planner, grant and offset suites passed
twice on Apple silicon.

For a separate assembly comparison use the same generated transfer fixture
at Apple Clang -O3 with memory statistics off. Fold the switch to each
constant. In a third copy constrain the proof to X28 with an empty
read-write inline assembly operand after admission and at frame derivation.
Count instructions in the root wrapper after graph inlining, including all
exit paths. The byte counts exclude alignment padding. SP-relative counts
include prologue and epilogue instructions across mutually exclusive paths.

| Variant | Instruction bytes | SP-relative instructions | Stack miss call sites |
| --- | ---: | ---: | ---: |
| Control | 1,500 | 8 | 2 |
| Compiler-managed | 1,332 | 8 | 1 |
| X28 constrained | 1,456 | 10 | 1 |

The compiler-managed variant avoids the extra register pressure. These
are static fixture counts and establish no application timing gain.

## Signed gameplay

The baseline already covered at least 99.896% of observed stack
operations. Subtract every affine access from direct hits and divide by
the sum of the stack class and generic stack traffic for this lower
bound. The candidate preserved the direct count and reduced frame probes
from 60,862,567 to 59,510,865. This removed 1,351,702 of 445,023,816
validations. All 2,142 original denials remained. The diagnostic Release
run recorded 13.558 ms initial compilation and 0.574 ms maximum later
compilation.

### Comparison protocol

Use the combined ARM runtime, service resume, scratch storage and lag one
from the [inventory](arm-inventory.md). Keep the control optimized.
Train Clang on the earlier 1813–1820 window with the candidate switch
unset and verify all 1,820 training returns. Use one signed Release binary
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

| Run | CPU mean | p50 | p95 | Max | Host mean | p50 | p95 | Max | CPU ≤10 | Host ≤16 | Both |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| A1 | 15.177 | 14.922 | 16.807 | 18.300 | 24.060 | 23.645 | 26.619 | 29.383 | 0 | 0 | 0 |
| B1 | 15.082 | 14.992 | 15.737 | 16.577 | 23.784 | 23.651 | 25.257 | 27.398 | 0 | 0 | 0 |
| B2 | 15.967 | 15.474 | 17.591 | 29.978 | 25.535 | 24.800 | 29.681 | 40.478 | 0 | 0 | 0 |
| A2 | 15.678 | 15.245 | 18.408 | 25.028 | 25.107 | 24.125 | 32.148 | 40.319 | 0 | 0 | 0 |

The A/B pair changed CPU by -0.095 ms and host by -0.276 ms (B minus A).
The B/A pair changed CPU by +0.289 ms and host by +0.428 ms (B minus A).

**Drop the extension.** The reverse pair regressed CPU and adjusted
host time. Both treatment medians were slower. Retain the existing
stack proof, which already exceeds 99% coverage. No extra transfer
branch or dedicated host register remains.
