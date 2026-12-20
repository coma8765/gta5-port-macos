# Optional Apple Silicon Unicorn dispatch patch

Run from the checkout on a physical Apple Silicon Mac. Supply the directory
containing the pinned prepare-cpu.sh, patches and deps.

```sh
experiments/jit-lock/build.sh ../../realtime-33ms
experiments/jit-lock/build.sh ../../realtime-33ms compare
experiments/jit-lock/build.sh ../../realtime-33ms counts
```

The default builds and tests the candidate. Use the printed UNICORN_ROOT
with the parent build.sh and relink the CPU consumer. Omit this override
to use the stock experimental library again. Each invocation extracts a
fresh copy under ignored build/, uses the recipe's archive check and patch
order, then builds x86 in arm64 Release with two jobs. No default build
target changes. Compare builds both versions. Counts adds a thread-local
counter inside Unicorn's protection wrapper to both versions for diagnostics.
Use the uninstrumented builds for timing and integration.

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
