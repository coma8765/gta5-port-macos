# Cold ARM64 backend study (#1123)

Use the bounded native templates for the next first-touch experiment. Keep
checked FEX for unsupported operations. Both paths completed this synthetic
startup in under 70 ms. Only the template path provided owner-callable
code with direct edges and substantial time left for other startup work.

## What ran

The signed test executable accepts three modes and no external code.
Each mode runs in a fresh process. The native test decodes only its own
synthetic forms, lowers them into fixed AArch64 instruction sequences,
packs the words and publishes one batch into a 256 KiB `MAP_JIT` allocation.
A single owner toggles JIT write protection around the copy and calls
`sys_icache_invalidate` before entry. The next publication waits for return.
The code never turns a guest address into a host pointer. Only two known
fixture buffers can supply a grant. An absent grant exits at the fault PC.

Nine cases cover the 8,192-block chain from `arm_warm.cpp`, taken and untaken
JNZ, overflow, a carry-producing prefix before unsupported LAHF, a copy,
read and write faults, and packed 32-bit addition. Forward branches target
the next packed block. The back edge uses SUBS and B.NE inside the slab.
The owner reconstructs final arithmetic flags using `guest_integer.hpp`.
A separate Unicorn process stops before INT3 or LAHF and checks the
corresponding exit against the touched GPRs, arithmetic flags, XMM0,
fault PC and 32-byte data buffer. The checked Engine API exposes only the
low half of XMM0 and omits EFLAGS. Both halves are visible in the vector
store. The test also rejects truncated input, a different branch displacement
and an unbounded loop count.

## Diagnostic result

Release arm64, Apple M3 Pro, macOS 27.3.1, 31 fresh process pairs with
alternating order. The shared host lease also had one live application.
Values are monotonic wall microseconds. Setup starts after fixture creation
and excludes process launch. Startup ends at the first service boundary.
Percentiles use the nearest rank on each column independently.

| Interval | Median | p95 | Maximum |
|---|---:|---:|---:|
| Native slab setup | 2.625 | 3.041 | 3.750 |
| Decode | 57.167 | 58.833 | 62.125 |
| Lower | 109.541 | 124.167 | 124.375 |
| Emit | 42.708 | 46.625 | 46.667 |
| Publish | 61.167 | 79.958 | 113.917 |
| First execution | 19.709 | 21.292 | 21.625 |
| **Native startup** | **299.292** | **323.792** | **354.875** |
| Checked engine setup and mappings | 880.958 | 1007.000 | 1111.708 |
| First checked execution including compilation | 62514.375 | 64104.375 | 64243.292 |
| Of which FEX CompileCode | 57322.220 | 58957.157 | 58969.477 |
| **Checked startup** | **63436.500** | **65012.834** | **65091.209** |
| Repeated native loop, 8,192 iterations | 16.084 | 16.125 | 16.167 |
| Repeated checked loop, 8,192 iterations | 20.250 | 21.000 | 25.000 |

The native chain emitted 229,384 bytes. FEX reported 6,462,672 bytes,
8,208 compiled records, 24 checked calls and no startup reference fallback.
The FEX compiler counter in `experiments/fex/metrics.patch` is nested inside
execution. It cannot separate decode, lowering, emission and publication.
The loop includes ADD, SUB, JNZ and one engine entry and exit per batch.

## Remaining gate

FEXCore's `Context::CompileRIP` and `CompileRIPCount` return void. The
checked code uses the FEX thread frame, flag representation, memory hooks
and exit path through `ExecuteThread` in `src/cpu/fexcore.cpp`. The installed
API supplies no direct block entry with the owner's register convention.
Reuse that checked adapter at explicit side exits. For #1125, bind the
native path to the program ABI, verify reachable immutable text and prove
precise handoff and resume after LAHF. The fixture stops at the boundary.
It does not implement fallback resumption, real memory permissions, or
application startup. The repeated input shape, simple flag lifetimes and
single publication favor the templates. Full application latency and
frame-stall limits remain unverified.

## Reproduce

Use the repository's Release Apple silicon build with testing enabled,
the patched FEX prefix, checked IR on, and no generated header, static
header or native fixture. The target uses `ps5_sign_cpu` with hardened
runtime and the project's allow-JIT entitlement.

```sh
python3 tools/bench_peer.py --wait 120 -- cmake --build build --target cold_backend_test
python3 tools/bench_peer.py --wait 120 -- ctest --test-dir build -R '^cpu\.cold_backend$' --repeat until-fail:2 --output-on-failure --no-tests=error
python3 tools/bench_peer.py --wait 120 -- python3 -B tests/cpu/cold_backend.py build/cold_backend_test --benchmark
```

A host that denies Unicorn cache-line discovery skips the test. The runner
prints nanoseconds and the count of synthetic startup totals at or above
70 ms. Both paths recorded zero of 31 in this diagnostic.
