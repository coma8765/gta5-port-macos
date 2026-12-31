# Cold register PUSH and POP (#1165)

The first-touch compiler emits one isolated leaf per 64-bit register
stack access. Compact opcodes 50–5F and register forms FF /6 and 8F /0
honor REX.B with or without REX.W. PUSH RSP reads the old value. POP RSP
keeps the loaded value. Neither operation modifies arithmetic flags.

Like CALL and RET, each leaf requires an aligned eight-byte RAM grant.
A denied grant hands the unchanged PC, registers and budget to checked
execution before any stack effect. Neighboring instructions retire
independently. Operand-size overrides and memory operands stay checked.

## Reproduction

Build `cold_stack_test` in a checked Apple silicon Release build without
a generated header. Run `ctest --test-dir build -R '^cpu\.cold_stack$'`.
The direct owner checks 128 forms, unsupported encodings, alignment,
page edges, protection changes and GPU fences. A second test compares
the public engine with Unicorn across budget cuts, RSP aliasing, a
misaligned stack and precise faults including a completed first PUSH.

```sh
python3 tools/bench_peer.py --wait 900 -- env PS5_FEX_AOT_CACHE= \
  PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_CONTINUOUS=1 PS5_FEX_PRIMARY=1 \
  PS5_FEX_PREFIX_POLLS=1 PS5_FEX_MULTIBLOCK=1 PS5_FEX_LINK_REGIONS=1 \
  PS5_FEX_FAST_GUARDS=1 PS5_FEX_BUDGETREG=1 build/cold_stack_test --benchmark
```

One warmup precedes 31 timed runs. Each executes 4,096 iterations of
three pushes, three pops, SUB and JNZ, ending at INT3. The timer measures
calling-thread CPU time around Engine::run. A serial Release comparison
used the same fixture with and without the new stack lowering.

| Run order | Median µs | p95 µs | Cumulative checked attempts | FEX compiles |
|---|---:|---:|---:|---:|
| Prior cold owner | 1,902.000 | 1,918.209 | 786,433 | 6 |
| Native stack | 241.041 | 247.500 | 0 | 0 |
| Native stack | 240.167 | 244.916 | 0 | 0 |
| Prior cold owner | 1,492.791 | 1,510.834 | 786,433 | 6 |

Counts include warmup and one initial refill on the prior owner.
These synthetic times measure a repeating aligned stack pattern. They
do not establish application frame cost or startup latency.
