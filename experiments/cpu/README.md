# CPU experiments

## Serialized Unicorn diagnostics

After building with Unicorn, run `python3 tests/cpu/serialized.py build` for the full comparison. The runner records the last completed stage and reason. Exit 77 indicates a blocked prerequisite. Exit 1 indicates a failed check. CTest covers smoke tests, fault controls and the report contract.

* `build/ps5_serialized bench` runs the fixed workload in one context.
* `build/ps5_serialized bench-pair` splits the same total work between two contexts with independent stacks and TLS. Each budget yield or service exit gives the other runnable context a turn. The switch count covers changes of guest context within ticks, summed across each 1,000-tick batch.
* `build/ps5_serialized 42` replays scheduling seed 42. The full run covers seeds 0 through 99 and measures cancellation after both contexts have resumed and made progress.

The diagnostic benchmark uses 16,384-instruction slices. The separate A/B session test deliberately uses two-instruction slices to force yields in tiny programs. See [integration evidence](../../docs/legacy/plan/ps5-macos-platform/STEP2.md) for the measured results.

## Step 1B CPU comparison

**Neither candidate qualifies for real input.** Keep Unicorn for single-threaded
diagnostics. Test a backend with coherent guest atomics next, or serialize guest
threads and rerun the ordering tests. Keep Rosetta restricted to synthetic probes.
Its direct host calls and unrestricted host memory access rule out guest execution
even if its TLS and placement failures are addressed.

## Reproduce on Apple silicon

Use Apple Clang, Rosetta, CMake, Python 3, and llvm-objcopy. The arm64 Unicorn
2.1.4 wheel provides headers and a static library. Its code stays local. Review
licensing before distributing binaries. From the repository root, with dependencies
already present, omit the pip command and set UNICORN_ROOT to your local prefix.

```sh
python3 -m pip install --target build/deps unicorn==2.1.4
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUNICORN_ROOT="$PWD/build/deps/unicorn"
cmake --build build --target ps5_unicorn ps5_rosetta
ctest --test-dir build -R 'cpu_compare|ps5_(unicorn|rosetta)_smoke' --output-on-failure
python3 experiments/cpu/run.py build/experiments/cpu > build/cpu.jsonl
```

Set CPU_OBJCOPY if llvm-objcopy is outside PATH and NDK 23.1.7779620.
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

For the isolated data-only loop accelerator, see [experimental Rosetta CPU usage and results](../../docs/legacy/rosetta-cpu.md). The direct native probe above remains synthetic-only.
