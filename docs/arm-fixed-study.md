# Additional fixed reads (#1097)

The candidate kept the four graph slots, then ranked ordinary references
by training frequency and allocated the remaining four slots in the
existing eight-page limit. It selected RIP-relative reads of four or
eight bytes whose entire width fit a guest page. Only a matching image
and admitted owner could bind a page. The dispatch borrowed read access
after a complete page check and reloaded the bytes on every operation.
An unsuccessful admission used the original checked path. Host pointers
were never serialized. Protection changes, remaps, GPU publication and
owner changes end the lifetime of these bindings.

The fixed-page and graph fixtures included changed images, mixed rights,
remaps, fences, boundary widths, and checks against independent backing.
Across the 119 held-out returns the candidate handled 9,722,737 of
11,702,682 previously generic fixed reads (83.08%, 71,853,388 bytes).
There were 1,100,522 successful admissions and zero page refusals. The
476 original generic fixed denials still transferred to recovery.
Validations fell by 8,622,215 to 436,401,601. Direct coverage rose from
88.91% to 89.36% in the diagnostic configuration. Graph fixed pages were
disabled in both inventory builds and enabled in both scored modes.

Page selection happened offline. There was no separate runtime table
construction. The first access paid each lazy page check. Release initial
compilation including warm preparation was 10.406 ms. The largest later
compile interval was 0.207 ms. These totals cannot isolate page binding.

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
| A1 | 15.469 | 15.081 | 17.745 | 31.077 | 24.331 | 23.601 | 29.032 | 43.537 | 0 | 0 | 0 |
| B1 | 14.801 | 14.688 | 15.351 | 17.417 | 23.289 | 23.116 | 24.267 | 26.730 | 0 | 0 | 0 |
| B2 | 14.797 | 14.770 | 15.173 | 15.466 | 23.289 | 23.207 | 24.073 | 27.292 | 0 | 0 | 0 |
| A2 | 15.747 | 15.122 | 17.737 | 25.211 | 24.942 | 23.934 | 30.029 | 38.768 | 0 | 0 | 0 |

The A/B pair changed CPU by -0.667 ms and host by -1.042 ms (B minus A).
The B/A pair changed CPU by -0.950 ms and host by -1.653 ms (B minus A).

Keep this candidate opt-in for the combined test. The host and CPU means
improved in both orders. Control tails were wider, so the means alone
overstate the median improvement. Neither mode passed the joint target.
The isolated comparison predates arena placement. Test the final set
again after integration.
