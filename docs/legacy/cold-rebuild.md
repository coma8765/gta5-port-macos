# Cold and checked recompilation diagnostics (#1162)

Use the [first-touch diagnostic controls](cold-observation.md) in a checked
Release build without a generated header. The live observer requires
`PS5_EXPERIMENT_ARM_COLD=1` and `PS5_ARM_COLD_CASE=cold`. The checked
series requires the pinned FEX metrics interface. Keep the raw log private.

```sh
grep -E '^ARM_(COLD_CHANGE|COLD_REBUILD|CHECKED_REBUILD) frame=1 ' "$LOG"
```

All fields are **cumulative per engine** at guest returns. For a later
window subtract the return immediately before its first frame. Nanoseconds
are compiler elapsed time. These series overlap existing counters.

| Row | Interpretation |
|---|---|
| `ARM_COLD_CHANGE` | Host writes overlapping executable code after setup, executable mappings (including initial mappings), committed data protection operations, data unmaps, rollbacks and unknown changes. `lost_*` counts native entries discarded when the owner observes a new text epoch. |
| `ARM_COLD_REBUILD` | Successful baseline publications by guest PC and single-instruction mode. `first` identifies a new key. A repeat is `overlap` if a recorded mutation touched its previous instruction span and `disjoint` if every recorded mutation missed it. `unknown` covers missing mutation history. `overflow` covers keys beyond the history cap. |
| `ARM_CHECKED_REBUILD` | First observed checked entry PC, repeated PC after an explicit adapter cache clear, repeated PC in the same clear generation, or unresolved attribution. `starts_at_clear` sums distinct observed starts since each prior explicit clear. Internal FEX evictions can change actual occupancy. |

A write can reproduce identical bytes. A disjoint source can still link
into changed code. Unknown mutation ranges and history loss never justify
retaining a block. All existing invalidation and publication guards remain
in effect. The diagnostic retains at most 1,024 mutation ranges and 262,144
keys per compiler. Negative decode entries and background promotions stay
outside the baseline publication totals.

For native generation, `first + overlap + disjoint + unknown + overflow`
must equal `ARM_COLD.compiled`. The matching `*_ns` sum includes lowering and
publication of successful baseline blocks. Lookup, failed decode, startup
and asynchronous work remain separate. For checked FEX, `first +
after_clear + same + unresolved` and their nanoseconds must match the
`compiled` and `ns` fields of `FEX_COMPILE frame compiled ns bytes refills`. The callback observes
successful entry PCs between compilations and at dispatcher boundaries.
A missing PC, missing emission, batched counter delta or exhausted
4,096-sample callback buffer goes to `unresolved`. Never substitute checked
dispatch wall time or a fallback entry PC for a compilation measurement.

## Which forms triggered compilation?

Run `python3 tools/arm_checked_compiles.py "$LOG"` on a single-engine
diagnostic. The JSON ranks cumulative costs at return 1 and through
return 1940, and subtracts return 1821 for the gameplay window. The
compiler's own counters still work with `PS5_FEX_TIMING=0`. No new
clock, visit lookup or byte fetch runs on a checked cache hit.

Two rows distinguish a checked **call** from a compiler **start**.

```text
ARM_CHECKED_VISIT frame trigger calls misses
ARM_CHECKED_COMPILE frame family bits addressing start trigger relation blocks compile_ns bytes
```

* `trigger` describes the requested instruction. `first` is the first
  checked visit to that PC in this session, `later` a subsequent visit,
  and `retry` an immediate re-entry following no retirement and a refill.
  A cache clear preserves visit history. `unknown` retains untracked work.
* `misses` counts calls where the compiled-block counter changed. A
  refill can retry without a compiler miss. Visit counts and misses
  reconcile to calls and calls minus hits in `FEX_FRAME`.
* `start` uses the four generation classes of `ARM_CHECKED_REBUILD`.
  `entry` indicates the compiled PC matched the requested PC. A distinct
  emitted start during that call is a `successor`. A single miss can
  compile several starts. Classification reads each start's own immutable
  text after the callback. An unknown instruction can still have a known
  generation. Missing attribution stays `unresolved`.
* Summing blocks, elapsed compilation time and emitted bytes must reproduce
  `FEX_COMPILE`. Each row covers all code generated at those starts,
  potentially including a long suffix. Its elapsed time overlaps checked
  execution time. The ranking does not predict the savings of lowering
  one instruction.

Build `cold_forms_test` and `cold_rebuild_test`, then run
`ctest --test-dir build -R '^cpu\.cold_(forms|rebuild)$' --repeat until-fail:2`.
The engine test covers cache hits, a refill, rewriting MOV to TEST, timing
disabled and tracing disabled. The deterministic callback fixture covers
one call emitting two distinct forms, a retry compile, a changed start
after a clear and a batch without a reliable start.

## Reproduce the baseline

Build `cold_rebuild_test` and run `ctest -R '^cpu.cold_rebuild$' -V` in
the build directory. The fixture runs checked FEX, the cold owner with
diagnostics disabled, and the same owner with tracing enabled. It compares
132 calls, including a hot loop, direct and cached indirect branches into
the mutable page, a crossing immediate and a checked LAHF on each page.

Two shared-host Release runs produced the same counts. Values below are
total microseconds across eleven synthetic returns in each run.

| Work | Blocks | Run 1 | Run 2 |
|---|---:|---:|---:|
| First native publication | 5 | 9.834 | 7.293 |
| Recompiled overlapping native text | 16 | 3.084 | 3.127 |
| Recompiled disjoint native text | 34 | 7.961 | 7.549 |
| First checked compilation | 2 | 68.541 | 66.125 |
| Checked recompilation after clear | 16 | 81.999 | 82.627 |

Eight page writes each discarded two overlapping bodies and three disjoint
bodies. A data-only protection change and subsequent data unmap discarded
five more disjoint bodies each. Those two changes did not clear checked
FEX. The untouched loop was still recompiled at every epoch. Selective
revocation, incoming-link validation and application timing remain open.
