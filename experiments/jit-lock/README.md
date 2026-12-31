# Checked Unicorn on Apple silicon

Use [Automatic](../../README.md#inspect-and-launch) for every game.
Standalone Unicorn and FEXCore execution is deprecated. The [static ARM64
build](../../README.md#build-and-test) still requires checked FEXCore and
Unicorn's `x86-checked-ret.h` for service resume. These probes exercise
the fallback library in isolation. They cannot verify a static or
pretrained program, first-touch compilation or gameplay.

## Select the checked library

With `PS5_OPTIMIZED_UNICORN=ON` in Release, the [CMake recipe](../cpu/optimized.cmake)
uses `PS5_UNICORN_ARCHIVE` if supplied. Otherwise it looks for
`unicorn-2.1.4.tar.gz` under `UNICORN_ROOT` and then in the build's `deps`
directory. It verifies the archive locally. With no archive, CMake looks
for headers and `libunicorn.a` under `UNICORN_ROOT`. For static launch this
must be a compatible checked prefix. The stock Python wheel lacks the
required checked return interface.

The patches apply to the [Unicorn 2.1.4 release](https://github.com/unicorn-engine/unicorn/tree/2.1.4) under the upstream GPLv2 license. runtime.patch combines the checked instruction guard, memory and TLB paths, register access and resident dispatch changes. dispatch.patch implements the protection policy below. The build creates a separate private prefix keyed by archive, script, patches and toolchain. Existing external installations stay untouched.

## Run the diagnostics

From the repository root, use the Release build with the pinned archive.
The [test definitions](../../src/cpu/targets.cmake) register
`cpu.register_reuse` only when CMake builds the checked library. Check
that both tests run. A skipped test leaves its behavior unverified.

```sh
cmake --build build --parallel 4 --target protect_test native_blocks_test
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^cpu[.](protect|register_reuse)$'
```

For the isolated dispatch probes, run the [build script](build.sh)
on a physical Apple silicon Mac. Each command creates a separate build.

```sh
experiments/jit-lock/build.sh build/deps/unicorn-2.1.4.tar.gz
experiments/jit-lock/build.sh build/deps/unicorn-2.1.4.tar.gz compare
experiments/jit-lock/build.sh build/deps/unicorn-2.1.4.tar.gz counts
```

The first command tests the optimized dispatch policy. `compare` tests
both policies. `counts` instruments the wrapper for diagnostics only.
These direct invocations omit the optional TLB patches. Use uninstrumented
runs for timing.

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

Historical local medians in thread CPU ns per iteration from six runs of seven samples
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
These loops isolate specific paths and do not predict frame time.
Use the [benchmarking guide](../../docs/benchmarking/README.md) to
measure the selected worker separately.

## Checked read-only RAM loads

The pinned Release recipe enables `PS5_CPU_RO_TLB` by default.
The checked Unicorn build uses direct ARM64 loads from ordinary readable,
non-writable RAM, including readable executable pages. This requires
the native instruction guard at run time.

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
PC, cancellation, stop and budget checks. Use `cpu.register_reuse` above
for the stop, resume, fault and flags comparison.

## Opt-outs for comparison

Set `PS5_TCG_REGISTER_REUSE=0` to discard register assignments at checked
hooks or `PS5_CLASSIC_GUARD_STORES=1` to emit the original execution and
rollback stores. Both variables are read when installing the guard.
Configure with `-DPS5_CPU_RO_TLB=OFF` to disable direct read-only loads or
`-DPS5_CPU_REUSE_MXCSR=OFF` to restore scalar flag checks and writes.
To select an existing prefix, configure a separate build with
`-DPS5_OPTIMIZED_UNICORN=OFF` and a matching `UNICORN_ROOT`. Patch
selection then depends on how that library was built.
