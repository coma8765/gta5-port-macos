# CPU experiments

These experiments use fixed synthetic workloads. For every game use
[Automatic](../../README.md#inspect-and-launch) with static ARM64 recompilation
or a separate build containing a matching pretrained ARM64 program.
[First-touch compilation](../../docs/architecture/README.md#how-the-arm64-code-is-prepared)
generates code during execution in compatible builds without a linked program.
Standalone FEXCore and Unicorn execution is deprecated. The live build still
uses them for checked fallback. The probes below measure reference behavior.

## Serialized Unicorn diagnostics

Use the [Release build](../../README.md#build-and-test) and build all targets
so that the [runner](../../tests/cpu/serialized.py) can run its required CTest
controls. Run the timing comparison alone on an idle host.

```sh
cmake --build build --parallel 4
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^cpu_(control|serialized(_tick|_report)?)$'
python3 -B tests/cpu/serialized.py build
```

The report records the last completed stage and reason. Exit 77 indicates a
blocked prerequisite. Exit 1 indicates a failed check. To isolate a case,
invoke the generated worker directly.

* `build/ps5_serialized bench` runs the fixed workload in one context.
* `build/ps5_serialized bench-pair` splits the same total work between two contexts with independent stacks and TLS. Each budget yield or service exit gives the other runnable context a turn. The switch count covers changes of guest context within ticks, summed across each 1,000-tick batch.
* `build/ps5_serialized 42` replays scheduling seed 42. The full run covers seeds 0 through 99 and measures cancellation after both contexts have resumed and made progress.

The [diagnostic benchmark](serialized.cpp) uses 16,384-instruction slices.
The [runner](../../tests/cpu/serialized.py) expects 200,000 locked increments
per seed, payload 12,345 and independent TLS values 101 and 102. A timing
result cannot override a failed state check. The [session test](../../tests/integration/session.cpp)
compares raw and loader-backed programs in A → B → A order. The service
exits must report EAX values 42, 13 and 42. The caller in B receives −22. Keep these scheduler checks separate
from [ARM64 worker admission](../../docs/testing/CPU.md).

## Step 1B CPU comparison

The original comparison ruled out both standalone candidates for game
execution. Concurrent Unicorn engines lost locked increments. The direct
Rosetta probe failed TLS and placement checks and has unrestricted host
memory access. Keep these workers restricted to embedded synthetic code.

## Reproduce on Apple silicon

From the repository root, use the same Release build with Rosetta installed.
The [comparison targets](CMakeLists.txt) need `llvm-objcopy`. Set
`-DCPU_OBJCOPY=/absolute/path/to/llvm-objcopy` at configure time to override
the NDK default. The original run used a Unicorn 2.1.4 wheel. The current
[checked library](../jit-lock/README.md) includes patches, so record the
library and build options when comparing results.

```sh
cmake --build build --target ps5_unicorn ps5_rosetta
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^(cpu_compare|ps5_(unicorn|rosetta)_smoke)$'
python3 -B experiments/cpu/run.py build/experiments/cpu > build/cpu.jsonl
```

CTest checks mapped arithmetic, SIMD, stack, copy and service behavior. Host
feature queries denied by a sandbox cause a skip. Run the full comparison in a
normal terminal. **It deliberately faults disposable workers** and can generate
macOS diagnostic reports. Each JSON line reports the decision for one candidate.
The script completes even when a candidate fails. Only fixed, embedded synthetic
text runs. No worker takes a path to a guest binary.

## Protocol

The measured build used macOS 26.7.3 (25G342), Apple M3 Pro, Apple Clang
21.0.0 (clang-2100.1.1.101), Release -O3, NDK llvm-objcopy 12.0.8, Unicorn
2.1.4, hardened runtime, ad hoc signing and allow-jit. Native pages were 16 KiB
and translated pages 4 KiB. The worker requires sysctl.proc_translated=1.
The tick text SHA-256 was
`71ce6b6c1c3d0a5eedaec4f89b5314924668ad868042451fe383ff1c9b476dee`.
The worker compares linked Mach-O text against the embedded bytes before running.
Rosetta applies RX permissions after copying into MAP_JIT. Both memory hints
avoid MAP_FIXED. Unicorn executes the same bytes from an RX guest mapping, with a
separate RW stack and shared RW data. A linked x86 host routine is inapplicable
to the arm64 emulator.

Both Unicorn engines map the same two TLS records. Each thread selects its own
FS base, switches to the other record and switches back. CTest also forces both
engines to use one base and requires a specific `fs_base` failure. The Python
comparison test injects timeouts and checks that each failed mode is reported
while the remaining checks run.

The fixed tick runs 100,000 branch iterations seeded with 0x51a7, 16,384 SSE2
paddd operations, a 512 KiB copy (1 MiB traffic) and 64 ordered callbacks.
Every sample checks the integer reference, all four lanes, stack alignment,
the full copy and return value. Timings include engine entry and service checks,
excluding host verification after return. After 100 warmups, use the worst
nearest-rank p95 across three batches of 1,000. Continue at ≤10 ms, profile
through 16.67 ms, then drop. Correctness failures override timing.

Cold launches include process creation, one service batch, one tick and teardown.
Cancellation measures from the ready handshake through exit, including a 2 ms
Unicorn execution deadline or 2 ms then SIGKILL for Rosetta. Process termination
cannot establish resumable interruption. Service cost includes one engine entry
per 64 calls. IPC is the median of 100 independent pipe echo round trips. IPC is
excluded from the tick. Peak bytes are ru_maxrss in the benchmark process.

## Local results

These are historical measurements from the Step 1B build described above.

| Path | Tick p50 / p95 in ms, batches 1–3 | Peak bytes | 64 services, µs | IPC, µs |
|---|---|---:|---:|---:|
| Unicorn mapped | 1.518 / 1.582 · 1.516 / 1.589 · 1.512 / 1.548 | 5,701,632 | 31.910 | 8.292 |
| Rosetta mapped | 0.145 / 0.161 · 0.130 / 0.144 · 0.130 / 0.140 | 4,177,920 | 0.253 | 5.000 |
| Rosetta linked control | 0.140 / 0.152 · 0.130 / 0.143 · 0.130 / 0.132 | 4,145,152 | 0.282 | — |

Both mapped paths passed 20/20 cold launches and 100/100 cancellations within
100 ms. Unicorn cold p50/p95 were 4.47/4.71 ms and maximum cancellation 3.83 ms.
Rosetta cold p50/p95 were 7.80/10.25 ms and maximum cancellation 6.51 ms.

- Unicorn returned the expected unmapped-read fault and distinct FS values.
  Two concurrent engines sharing a host page observed the published payload,
  but their locked increments missed the expected 200,000 total. This race may
  vary between runs. A later pass cannot clear the recorded failure.
- Both Rosetta variants passed the publication and locked increment checks.
  The FSGSBASE path died with SIGILL before establishing two independent TLS
  values. A null load caused host SIGSEGV. The data hint at 0x7000000000
  matched, but the JIT allocation at the 0x6000000000 hint was relocated.
  Only the mapped variant requests the JIT text address.

The tick measures a synthetic subset. AVX, game cadence, real software speed,
complete guest isolation and the guest service ABI remain unverified here.

## Compare checked byte loops

The [loop controls](../../tests/cpu/complement_copy.cpp) compare complement
copy and conditional updates on checked input buffers. The ARM64 path
runs in the parent. The Rosetta control uses an adjacent signed x86_64
helper and requires Rosetta 2. Neither is a live CPU selector.

```sh
cmake --build build --target complement_copy_test
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^cpu[.](complement_copy|arm64_batches|rosetta)$'
build/complement_copy_test --benchmark
```

Run the timed command alone after the controls pass. Compare stable and
changing inputs separately because result reuse changes the work performed.
For generated graph and adapter measurements see the
[CPU measurement guide](../../docs/benchmarking/CPU.md).
