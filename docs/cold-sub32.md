# Cold SUB r32,m32 (#1165)

Only opcode 2B with a 32-bit register destination and memory source
uses this lowering. A memory destination still needs an independent
write proof and fault ordering. The diagnostic form named `sub` counts
both directions, so its total checked time is an upper bound.

The owner resolves the original address before writing the destination,
including when a register is also the base or index. One isolated leaf
requires an ordinary four-byte read grant. An aligned LDAR reads the
source before SUB zero-extends the result. The leaf returns result and
source for the existing arithmetic flag reconstruction. An unaligned
read uses the same full-span grant, an acquire copy into a temporary,
and the same flag helper. On denial, checked execution gets the original
PC, registers, flags and budget.

## Reproduction

Build `cold_sub32_test` in a checked Release build without a generated
header. Run `ctest --test-dir build -R '^cpu\.cold_sub32$'`. The direct
owner test checks aliases, RIP-relative addressing, extended SIB registers,
unsupported forms, truncated input, cancellation and memory revocation.
The public-engine test captures the guest flags through PUSHFQ and POP
and compares against Unicorn across aligned, misaligned and cross-page
reads, budget splits and faults.

```sh
python3 tools/bench_peer.py --wait 900 -- env PS5_FEX_AOT_CACHE= \
  PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_CONTINUOUS=1 PS5_FEX_PRIMARY=1 \
  PS5_FEX_PREFIX_POLLS=1 PS5_FEX_MULTIBLOCK=1 PS5_FEX_LINK_REGIONS=1 \
  PS5_FEX_FAST_GUARDS=1 PS5_FEX_BUDGETREG=1 build/cold_sub32_test --benchmark
```

Every iteration subtracts one indexed word and one fixed-base word from
EAX, decrements ECX and branches. The scan covers 4,096 32-bit words.
One warmup precedes 31 timed runs per process. The timer measures
calling-thread CPU time around Engine::run. Counts include warmup.

The serial Release comparison used the same scan with the prior compiler
and with the new lowering.

| Run order | Median µs | p95 µs | Checked attempts | FEX compiles |
|---|---:|---:|---:|---:|
| Prior cold owner | 640.208 | 649.792 | 262,148 | 2 |
| Native SUB | 131.250 | 132.000 | 0 | 0 |
| Native SUB | 138.875 | 154.917 | 0 | 0 |
| Prior cold owner | 732.875 | 773.167 | 262,148 | 2 |

The prior path needed four refills. Both native runs retired all 524,288
non-service instructions through the cold owner. This measures an aligned
synthetic pattern. Startup and gameplay costs still require application
measurements.
