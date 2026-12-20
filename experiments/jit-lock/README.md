# Checked Unicorn on Apple silicon

The default native Release recipe uses the source archive from the [build guide](../../README.md). CMake looks for an explicit PS5_UNICORN_ARCHIVE, then unicorn-2.1.4.tar.gz under UNICORN_ROOT and the build directory's deps folder. A missing archive leaves a prebuilt installation usable. Explicit bad archives fail verification. No dependency is downloaded at configure time.

The patches apply to the [Unicorn 2.1.4 release](https://github.com/unicorn-engine/unicorn/tree/2.1.4) under the upstream GPLv2 license. runtime.patch combines the checked instruction guard, memory and TLB paths, register access and resident dispatch changes. dispatch.patch implements the protection policy below. The build creates a separate private prefix keyed by archive, script, patches and toolchain. Existing external installations stay untouched.

For standalone probes, run these commands on a physical Apple silicon Mac.

```sh
experiments/jit-lock/build.sh build/deps/unicorn-2.1.4.tar.gz
experiments/jit-lock/build.sh build/deps/unicorn-2.1.4.tar.gz compare
experiments/jit-lock/build.sh build/deps/unicorn-2.1.4.tar.gz counts
```

The first command builds and tests the optimized library. Compare builds both dispatch policies. Counts instruments the wrapper for diagnostics only. Use the uninstrumented output for timing.

## Protection model

Keep translated code executable across cached dispatch, stop requests and
exception returns. Only call tb_exec_lock on entry if Unicorn's existing
current_executable bit says the engine needs to switch. Code generation,
jump linking, invalidation and flush keep their own write windows and
instruction cache handling. The outer API still saves and restores caller
permissions. The patch changes no callback guards, synchronization, budgets
or hook checks. It adds no shared state. Use one running thread per engine.
As in the input backend, directly emitted code hooks must preserve the
thread's JIT mode. They can return straight into translated code.

Recheck every new code-cache writer when rebasing. The optimization relies
on writers explicitly opening a write window, including those reached after
a longjmp. Other platforms and assertion-enabled builds keep the old paths.

## Generated x86-64 probe

The probe checks independent engines on two threads, cached and cold
execution, register results, code replacement and invalidation, stops,
RIP redirection, an unmapped fetch and recovery. A guarded CPUID callback
deliberately returns in write mode. The test verifies executable callback
entry and restoration of a writable caller. The mode check uses the same
Apple Silicon permission register as Unicorn and requires a readable mask.

Local medians in thread CPU ns per iteration from six runs of seven samples
each, with 500,000 iterations per sample or 50,000 for stop. The last two
columns count protection API calls across one separate seven-sample run.
They include API boundaries and any translation work inside the sample.

| Workload | Base ns | Patched ns | Base calls | Patched calls |
|---|---:|---:|---:|---:|
| PUSHFQ / POPFQ dispatch loop | 126.78 | 58.43 | 7,000,042 | 56 |
| Start and stop from a code hook | 190.32 | 124.84 | 700,000 | 0 |
| Chained loop | 4.51 | 4.48 | | |
| Chained loop with code hook | 13.47 | 13.06 | | |
| Guarded CPUID | 54.93 | 53.07 | | |

Timing varied with host load. Treat small control differences as noise.
These loops isolate specific paths and do not predict frame time. Measure
the full workload centrally before adopting the optional library.

## Checked read-only RAM loads

Pinned Release builds use direct ARM64 loads from ordinary readable, non-writable RAM, including readable
executable pages. This option only affects the checked
Unicorn build and requires the native instruction guard at run time.

Generated loads compare a separate tag in existing TLB padding. The tag
travels with the entry through victim swaps and participates in page
invalidation. Stores, helper reads and atomic operations keep their original
permission tags. Snapshot, hooked and special pages keep the slow path.
Run `cpu.protect` to check repeated loads, protection transitions, denied
stores and a fault crossing into an unmapped page.

With `PS5_CPU_RO_TLB=ON`, opt into `-DPS5_CPU_PAIRED_TLB=ON` to emit a
single ARM64 LDP for the read comparator and host addend. Data helpers
also reuse exact, unmasked page matches after a TLB refill or victim
swap. Crossings, snapshots, hook pages, MMIO and flagged entries use
the ordinary helper. Run `cpu.protect` to verify hook changes, aliasing,
permission revocation and mapping replacement.

## Register reuse

By default, the checked ARM64 translator retains TCG globals across code hooks on a
subset of immutable x86 register operations.
The adapter qualifies only register forms of ADD, OR, AND, SUB, XOR, CMP,
TEST and MOV with an optional REX prefix. Their code callbacks cannot
apply guest corrections, including on the deadline path. TCG still
synchronizes globals to memory before callbacks and preserves the existing
PC, cancellation, stop and budget checks. Run `ctest --test-dir BUILD -R
cpu.register_reuse` for the stop, resume, fault and flags comparison.

## Opt-outs for comparison

Set `PS5_TCG_REGISTER_REUSE=0` to discard register assignments at checked
hooks or `PS5_CLASSIC_GUARD_STORES=1` to emit the original execution and
rollback stores. Both variables are read when installing the guard.
Configure with `-DPS5_CPU_RO_TLB=OFF` to disable direct read-only loads or
`-DPS5_CPU_REUSE_MXCSR=OFF` to restore scalar flag checks and writes.
The original external Unicorn path remains available via
`-DPS5_OPTIMIZED_UNICORN=OFF` and a matching `UNICORN_ROOT`.
