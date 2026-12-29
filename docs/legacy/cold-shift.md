# Immediate register shifts (#1165)

With `PS5_EXPERIMENT_ARM_COLD=1`, the cold compiler accepts SHL, SHR
and SAR on 32-bit and 64-bit registers. It recognizes C1 with an imm8
and D1 with implicit one, restricted to ModRM groups /4, /5 and /7.
Memory destinations, CL counts, rotates, /6 and narrow operands retain
the checked route.

Counts use the low five or six bits. A masked zero preserves every flag
and the prior flag producer. Writing a 32-bit register still zeroes its
high half. For a nonzero count the ARM code shifts the original value
by both `n` and `n-1`. X10 holds the result for ZF and register-loop
backedges. X9 holds the penultimate value, whose high bit for SHL or low
bit for SHR and SAR gives CF. The sign change between X9 and X10 gives
OF. This reproduces pinned checked FEX and Unicorn for counts above one
where x86 leaves OF undefined. Both also clear the undefined AF.

## Checks

Use a signed Release build without a generated header.

```sh
cmake --build build --target cold_shift_test cold_optimizer_test
ctest --test-dir build -R '^cpu\.(cold_shift(_oracle)?|continuous_fex_shift|cold_optimizer)$' --repeat until-fail:2
env PS5_FEX_AOT_CACHE= PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_CONTINUOUS=1 \
    PS5_FEX_PRIMARY=1 PS5_FEX_PREFIX_POLLS=1 PS5_FEX_TIMING=0 \
    build/cold_shift_test --benchmark
```

The direct test compares 13,878 executions against one-bit steps across
all 256 imm8 values and D1. It checks register aliases, flags, exact
charging and declines. The same full-engine fixture compares Unicorn
with checked FEX and with the cold compiler, including SETO, SETB and
PUSHFQ after a service return. The optimizer fixture checks a promoted
loop where a masked zero must preserve SHL's flags across JNZ and seven
budget cuts.

## Synthetic timing

The same signed Release fixture ran with the emitter at `deafd102` and
with this change. Each pass resets one guest thread at 192 distinct
register shifts, 32 per operation and width. INT3 ends each visit. A
separate `--diagnose` run attributed all 192 original checked compiler
starts to the six register forms. The new emitter published 192 native
blocks and required zero checked calls or compilations in all 16 passes.

Each mode used one warm-up pair followed by 15 alternating pairs of
fresh processes on a shared host. Values are medians of thread CPU time
in microseconds. Each process measured one first pass and the median
of 15 warm passes.

| PS5_FEX_TIMING | First before | First after | Warm before | Warm after |
|---|---:|---:|---:|---:|
| 0 | 1,639.625 | 259.792 | 177.125 | 177.709 |
| 1 | 1,649.083 | 270.375 | 186.167 | 187.291 |

First-pass CPU time fell in all 30 pairs. With detailed timing off,
checked compilation accounted for 1,306.920 µs and 132,096 emitted
bytes before the change. Native generation and publication took
56.527 µs. Those clocks overlap execution. Warm medians rose by 0.33%
and 0.60% respectively in this reset-heavy fixture. The result supports
a first-visit saving. It does not establish a gameplay improvement.
