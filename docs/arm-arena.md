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
