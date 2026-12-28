# First-touch VEX controls (#1155)

These synthetic controls cover two candidate instruction families. Their
frequency in the game is unknown. Ranking reached forms by dynamic calls
and time, then checking the same replay, remains necessary before claiming
a gameplay improvement.

## Scope and ownership

Use the [first-touch build](cold-first-touch.md) with
`PS5_EXPERIMENT_ARM_COLD=1`. The emitter recognizes VXORPS, VXORPD and
VPXOR with identical register sources. It reuses the checked 0F-map move
decoder for packed 128-bit and 256-bit register copies and unaligned
VMOVUPS, VMOVUPD and VMOVDQU memory moves. Scalar merges, aligned memory
forms, arithmetic and non-identical XOR sources retain checked execution.

```text
reached VEX PC -> validated instruction bytes -> isolated vector leaf
   missing source -> import only the missing live YMM -> retry same PC
   memory operand -> prove entire width -> ordered load or store
   denied operand -> checked retry at unchanged PC
   success -> mark precisely the written lanes -> integer code or service
```

A register destination always defines both halves of its YMM. A 128-bit
move clears the high half, including when the destination aliases its
source. A zero idiom needs no source import. Dirty lanes take priority over
the paused context. No flags or FP controls are modified. The leaf uses
the existing memory rights, GPU fences and generation rules. Keeping the
operand boundary on register moves also excludes these leaves from the
integer loop optimizer.

## Two checks

Build `cold_vex_test` and run
`ctest --test-dir build -R '^cpu\.cold_vex$' --repeat until-fail:2`.
The fixture first compares all 512 bytes of sixteen YMMs, EFLAGS, MXCSR,
integer state, traps, 28 budget cuts and denied cross-page transfers against
the reference engine. It runs with the switch off and with both eager and
lazy vector imports enabled separately. A direct compiler test observes
the state before checked recovery for truncated VEX, reserved operands,
an unrecognized map, unsupported operations and a missing second page.
It also tests a missing source and a newer dirty destination in isolation.

## Measured synthetic comparison

The same signed Release fixture ran before and after adding vector leaves
in separate processes. The control used the C7 engine at `04e4592d`. Both
used eager banks, prefix polls, an empty AOT cache and the checked primary
continuous engine. Measurements are medians of 15 alternating pairs after
a warm-up pair on a shared host. The warm loop times 128 thread resets and
runs to the first service. The observation dump and deliberate faults
follow the measured interval.

| Metric | C7 | With vector leaves |
|---|---:|---:|
| Warm guest charges | 3,712 | 3,712 |
| Warm checked attempts | 3,072 | 0 |
| Warm reference calls | 128 | 0 |
| Warm thread CPU, µs | 353.000 | 145.625 |
| First engine run, elapsed µs | 934.583 | 19.958 |
| First checked compilation, µs | 877.000 | 0 |
| First cold code generation and publication, µs | 10.001 | 13.414 |

The earlier reference calls on this fixture came from memory alignment.
The first engine run includes compiler work. Its component clocks must
not be added a second time. These measurements exclude loading, game
initialization and frame presentation. They cannot establish startup
or frame-time targets.
