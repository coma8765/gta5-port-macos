# CPU execution and memory

[Automatic](README.md) uses one session path. A [static worker](STATIC_COMPILATION_ARCHITECTURE.md)
or a [pretrained program](PRETRAINED.md) must match the loaded executable
before it can run. The admitted dispatcher owns the guest program counter
(PC) and instruction budget. This is the **owner** in logs and tests.

## Where execution can change hands

| Boundary | Required behavior |
| --- | --- |
| [Admission](../../src/cpu/arm_native.cpp#L922-L982) | Check the immutable executable ranges, including gaps between compiled blocks. A registry must select exactly one program. Revalidate on a text generation change. A running session cannot switch programs. |
| [Generated block](../../src/cpu/arm_native.cpp#L994-L1087) | Commit the completed prefix and preserve the next PC, registers, flags and remaining budget. A stop, cancellation or failed guard must leave a precise continuation. |
| [Checked step](../../src/cpu/fexcore.cpp#L3211-L3265) | At a missing entry or an unsupported operation the owner can request checked FEX execution. A refill can retry the same PC without retiring a guest instruction. The [outer loop](../../src/cpu/unicorn.cpp#L2499-L2622) can resume Unicorn when needed. |
| [Service return](../../tests/cpu/native_service_resume.cpp) | Commit a checked return once. A changed return site, unmapped stack, pending work, stop or exhausted budget can prevent the fast return. Test the continuation and the service count together. |

Standalone FEXCore and Unicorn execution is deprecated. A missing owner
stops live execution before guest entry. The [launch settings](../../experiments/live/arm_launch.hpp)
reject conflicting overrides, including requests for standalone FEX coverage,
N0 collection, edge training and the inversion experiment. For reference
comparisons use the [generated CPU controls](../testing/CPU.md).

## Forwarding scalar XMM values

With `--graph-offsets` the [scalar planner](../../tools/graph_scalar.py)
can keep up to two XMM register values in locals across checked narrow
moves. It ranks candidates by stores that can use a pending value and
loads that replace one. A second local must eliminate at least one write
to the register bank. Trace weights influence ranking. The compiler checks
safety across every path, including paths absent from the trace.

Every external graph entry starts empty. A block can inherit a register
only when every incoming path supplies it, even if values or widths differ.
A failed load preserves the previous value. The [emitter](../../tools/native_graph_emit.py)
keeps guest memory operations in order at their original widths and
permissions. An edge writes back each value the next block cannot inherit.
A helper gets the registers it might read or change, or both values when
its effects are unknown. All remaining values are written back on exit,
including cancellation, a short budget or a failed stack check.
[Compare the three scalar loops](../benchmarking/CPU.md#compare-scalar-forwarding)
after changing these rules.

## When a memory access is safe

The [checked memory implementation](../../src/cpu/fex_memory.cpp) maintains
guest permissions at 4 KiB granularity. Neighboring guest pages can share a
host page and still have different rights. A grant lets generated code reuse
a validated address range under the same conditions. It does not cache the
value. In particular, a read grant cannot authorize a store.

- The [generated dispatcher](../../src/cpu/arm_native.cpp) can reuse checked
  stack, data and fixed read ranges. Fixed reads require the instruction's
  full width to fit the proved range. Crossing a page needs access to both
  parts. The direct memory path requires data offsets and owner execution.
  For an isolated control, start a new worker with
  `PS5_EXPERIMENT_ARM_DIRECT_MEMORY=0`. Leave it unset for normal operation.
- A [stack range](../../tools/graph_offsets.py) can cover several compatible
  accesses relative to the same stack pointer. A pivot or an unknown
  change to that pointer needs another check. POP and RET read current
  guest bytes. Do not carry a borrowed stack pointer through a service or
  thread switch.
- A GPU fence or watch can narrow access. Check the exact bytes and direction
  on the slow path. Never extend a one-access authorization into a persistent
  window. [Revocation tests](../../tests/cpu/native_memory.cpp) cover changing
  restrictions, atomic updates and aliasing.
- Pause the owner and finish using borrowed pointers before
  [unmapping data](../../src/cpu/unicorn.cpp#L3005-L3077). The engine joins
  pending GPU work and rejects recursive removal during retirement. The
  nonempty range must fit one data mapping and be aligned to 4 KiB, or
  16 KiB for GPU-visible fragments. Code requires the module removal path.
  Surviving fragments retain their backing. Reacquire grants after a mapping
  or permission change, even when the same guest address is reused.

## First-touch compilation

A separate checked Release build without a linked program, static launch,
a FEX region header or replay can compile reached code on demand.
The [worker](../../experiments/live/arm_launch.hpp) supplies
`PS5_EXPERIMENT_ARM_COLD=1`. Use the [first-touch tests](../testing/CPU.md#first-touch-controls)
when changing this compiler.

The [compiler](../../src/cpu/cold_compiler.cpp) decodes immutable guest text,
emits bounded ARM64 blocks into a 16 MiB per-session JIT allocation and
indexes at most 131,072 positive and negative results. It publishes code
under JIT write protection and synchronizes the instruction cache. A text
generation change invalidates earlier results. An unsupported instruction
or a full cache can use checked execution **after** admission.

If startup reports `ARM_COLD_UNAVAILABLE jit_write_protection_unsupported`
or `ARM_COLD_UNAVAILABLE jit_allocation errno=N`, the owner cannot start.
Live execution fails with `arm_runtime_unavailable`. The signed capability
probe separately exercises recovery in a test engine.

The optional [recipe cache](../../src/cpu/cold_cache.cpp) stores hints for
reached loops. With first-touch enabled, set `PS5_ARM_CACHE_ROOT` to an
existing private absolute directory. Leave `PS5_ARM_COLD_CASE` unset or
set it to `warm` to allow storage. Use `cold` to disable access. Even on
a hit the [session](../../src/cpu/cold_recipe_session.cpp) needs a fresh
local compilation against the current text. Keep `ARM_RECIPE` counts
separate from [signed worker reuse](STATIC_COMPILATION_ARCHITECTURE.md#worker-cache).
