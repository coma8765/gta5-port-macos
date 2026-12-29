# First-touch VEX controls (#1155)

These synthetic controls cover vector zeroing, packed copies and scalar
memory transfers. Use the [reached-form report](cold-observation.md) and a
matched replay to measure the impact on guest returns.

## Scope and ownership

Use the [first-touch build](cold-first-touch.md) with
`PS5_EXPERIMENT_ARM_COLD=1`. The emitter recognizes VXORPS, VXORPD and
VPXOR with identical register sources. It reuses the checked 0F-map move
decoder for packed 128-bit and 256-bit register copies and unaligned
VMOVUPS, VMOVUPD and VMOVDQU memory moves. VMOVSS and VMOVSD memory
operands use exactly four or eight bytes. VMOVAPS, VMOVAPD and VMOVDQA
memory transfers require full natural alignment. Scalar register merges,
arithmetic and non-identical XOR sources retain checked execution.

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

For VMOVSS and VMOVSD, the shared decoder requires a 0F-map memory
transfer, opcode 0x10 or 0x11, scalar prefix, L=0 and reserved vvvv=1111.
A scalar load copies the bits into S0 or D0, which clears the rest of Q0.
The leaf writes Q0 to the low half and clears the full upper half of the
destination YMM. A scalar store imports the current source only when
absent, then writes just the low lane. The same barriers order both
scalar and packed accesses. A signaling NaN is copied as raw data.

## Two checks

Build `cold_vex_test` and run
`ctest --test-dir build -R '^cpu\.cold_vex$' --repeat until-fail:2`.
The fixture first compares all 512 bytes of sixteen YMMs, EFLAGS, MXCSR,
integer state, traps, 32 budget cuts and denied cross-page transfers against
the reference engine. It runs with the switch off and with both eager and
lazy vector imports enabled separately. A direct compiler test observes
the state before checked recovery for truncated VEX, reserved operands,
an unrecognized map, unsupported operations and a missing second page.
It also tests exact last-byte reads, a GPU fence and a read-only page
that permits the load but rejects the following
store. After permissions are restored the store must consume the dirty
value without importing the stale source. Guard bytes check both widths.

## Original packed-move comparison

The original signed Release fixture ran in separate processes with and
without packed copies. The control used the C7 engine at `04e4592d`. Both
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

## Scalar memory comparison (#1165)

The expanded `cold_vex_test --bench` fixture executes one VMOVSS load and
store plus one VMOVSD load and store among its 32 native instructions.
Two scalar accesses cross guest pages. A single Release fixture object was linked
against the library at `d9596f27` and the one with scalar memory support.
Both executables were signed. The settings matched the earlier comparison
with eager vector banks. Each timing mode used a warm-up pair and 15
alternating pairs on a shared host.

| Median thread CPU for 128 resets and runs | Before | With scalar transfers |
|---|---:|---:|
| PS5_FEX_TIMING=0 | 324.000 µs | 150.375 µs |
| PS5_FEX_TIMING=1 | 349.000 µs | 159.958 µs |

All 30 pairs improved. Checked calls fell from 512 to zero, and reference
calls fell from 256 to zero. Native charges rose from 3,584 to 4,096.
The measured batch includes only the path to the first service, before
the vector dumps and deliberate faults. The page crossings make this a
specific stress case. A separate matched replay is needed to measure
gameplay impact.

## Aligned memory moves (#1165)

The owner accepts the same aligned memory encodings as the vector
reference. VMOVAPS and VMOVAPD use VEX map 0F, opcodes 0x28/0x29 and
prefix values 0/1. VMOVDQA uses 0x6f/0x7f with prefix value 1. Both
two- and three-byte VEX prefixes require raw vvvv=1111. L selects 16
or 32 bytes. The legacy FEX fragment rewriter retains its narrower
compatibility subset.

The owner recomputes the effective address for each access. Failing
the full 16- or 32-byte alignment check leaves the PC, budget and
registers untouched. The original checked bridge reports the alignment
fault before any page fault. Aligned transfers still need a complete
memory grant. A 128-bit load clears the destination YMM high half, and
a store preserves both source halves.

Build the signed `cold_aligned_test` target and run the following.

    ctest --test-dir build -R '^cpu\.cold_aligned$' --repeat until-fail:2

The engine comparison with Unicorn covers six family and width
combinations with high vector registers, a read ending at the last
mapped byte, independent and dependent stores, seven budget cuts,
and fault priority against unmapped and read-only memory. A direct
compiler check inspects the pristine bank and guards on misalignment,
invalid reserved fields and GPU fences before any fallback can run.

### Aligned synthetic comparison

Run `cold_aligned_test --bench` under the same eager-bank settings as
the scalar comparison. The signed Release builds used the same fixture
object and runtime, replacing the first-touch compiler from `2424ca79`.
The fixture warms each form once. It then measures 64 repetitions of
the six forms, including thread reset, two seed instructions, one
aligned load, two aligned stores, two observation stores and INT3.

| Median thread CPU for 384 runs | Before | With aligned transfers |
|---|---:|---:|
| PS5_FEX_TIMING=0 | 599.000 µs | 350.375 µs |
| PS5_FEX_TIMING=1 | 636.292 µs | 367.459 µs |

Across 15 alternating pairs per timing mode after a warm-up pair on a
shared host, the native path was faster in all 30 comparisons. Checked
calls fell from 1,152 to zero, reference calls from 384 to zero and
native charges rose from 1,536 to 2,688. The measurement excludes
deliberate faults and cannot establish an application frame-time gain.
