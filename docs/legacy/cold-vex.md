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
operands use exactly four or eight bytes. VMOVLPS and VMOVLPD stores
write the low eight bytes. VMOVAPS, VMOVAPD and VMOVDQA
memory transfers require full natural alignment. Scalar register merges,
arithmetic and non-identical XOR sources retain checked execution.

```text
reached VEX PC -> validated instruction bytes -> vector leaf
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
integer state, traps, 34 budget cuts and denied cross-page transfers against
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

The earlier `cold_vex_test --bench` fixture executed one VMOVSS load and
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

## Low-lane stores (#1165)

The shared move decoder admits memory-only opcode 0x13 on map 0F with
prefix values 0 or 1, reserved vvvv=1111 and L=0. The three-byte VEX
encoding uses the decoder's W=0 subset. The emitter borrows the low XMM
half, requires an eight-byte write grant and uses the ordered D0 store
without marking any register dirty. Opcode 0x12 merge loads stay checked.

The missing-last-byte control exposed a partial write in Unicorn's
delegated VMOVLPD. The reference engine now checks all eight bytes before
writing either low-lane form, including indexed addresses. `cpu.vector`
checks the fault address and unchanged bytes with and without the native
instruction guard. `cpu.cold_vex` also checks the last legal destination,
GPU fences, read-only memory, lazy import and dirty source reuse.

The 34-instruction fixture adds an aligned VMOVLPD and an indexed,
unaligned VMOVLPS. The signed Release comparison used the same fixture
and corrected reference on both sides, replacing only the cold compiler
from `7c7ebb22`. Each timing mode used one warm-up pair and 15 alternating
pairs on a shared host with eager banks.

| Median thread CPU for 128 resets and runs | Before | With low-lane stores | Faster pairs |
|---|---:|---:|---:|
| PS5_FEX_TIMING=0 | 171.541 µs | 155.375 µs | 14/15 |
| PS5_FEX_TIMING=1 | 177.125 µs | 170.958 µs | 10/15 |

Warm checked calls fell from 256 to zero. Reference calls remained zero
and native charges rose from 4,096 to 4,352. The timing includes work
through the first service only. Frame impact requires a matched replay.

## Grouping existing vector operations

A linked leaf can execute up to 16 supported vector instructions. A
single memory load may come first. Subsequent instructions are register
copies, zero idioms or register VINSERTPS operations. A store always owns a separate leaf. The first
instruction retains its own length for RIP addressing. Each register
move updates the split banks immediately, including the upper half.

The compiler collects reads before the first write of each register.
If any external source is absent, the owner selects the original
single-instruction leaf. This keeps a denied load ahead of a later
missing source. A prior write prevents any stale lazy import. A short
budget or interior stop or service also selects single instructions.

Each suffix starts with an acquire load of the cancellation byte.
On cancellation the return value encodes the completed instruction
count, byte length and dirty YMM mask. Normal execution skips the exit
stubs. The builder checks the space for both paths before appending.
A maximal load plus fifteen packed register copies fits in 142 of the
152 available words.

Use consecutive `ARM_COLD_LINKS` snapshots to compute interval deltas.

| Fields | Cumulative meaning |
|---|---|
| `vector_plans`, `vector_planned` | Published groups and their instruction count |
| `vector_runs`, `vector_instructions` | Completed groups and their instruction count |
| `vector_splits`, `vector_lazy` | Single-leaf selections and the subset with a missing input |
| `vector_cuts` | Partial returns on cancellation |

Subtract completed runs from their instruction count to get the saved
native calls for completed groups. Cancelled prefixes still contribute
their actual retirements to `ARM_COLD charges`.

### Checks and timing

`cpu.cold_vex` compares the full 512-byte vector state with Unicorn after
service returns and cuts. A direct fixture compares one grouped invocation
with sixteen independent ones. It checks all fifteen interior budgets,
stops, services and cancellation points. The test makes the first byte
written by each selected instruction the cancellation signal. It also
covers a fenced cross-page read, a dirty input, a missing input and a
denied second access.

The signed Release `cold_vex_test --bench` comparison used `9992f138` as
the control. Both paths retire 34 native instructions and INT3, with
zero checked calls through the measured service. The eight consecutive
register operations reduced native invocations from 33 to 26 per run.
First-pass native code grew from 796 to 880 bytes. The first and warm
snapshots show one published group, then 129 completed groups comprising
1,032 instructions. Each row below uses one warm-up pair and 15
alternating pairs on a shared host. Times are median thread CPU
microseconds per 128 resets and runs.

| Banks | PS5_FEX_TIMING | Before | Grouped | Faster pairs |
|---|---:|---:|---:|---:|
| Eager | 0 | 160.667 | 150.917 | 13/15 |
| Eager | 1 | 164.458 | 154.708 | 14/15 |
| Lazy | 0 | 197.083 | 187.750 | 12/15 |
| Lazy | 1 | 200.792 | 192.208 | 15/15 |

This fixture intentionally contains consecutive copies. Application
coverage and frame impact require a matched replay.

## VINSERTPS (#1165)

The cold emitter accepts map 0F3A, opcode 21, pp=1, W=0 and L=0.
A register source requires the unused VEX.X bit set in the raw prefix.
The selected dword comes from bits 7–6 of the control byte for register
operands. A memory operand always reads exactly four bytes and ignores
those two bits. The RIP base includes the immediate. The read retains
the ordinary proof and load barrier even if all output lanes are masked.

Bits 5–4 select the insertion lane and bits 3–0 zero the indicated
result lanes. The emitter reads only input registers that contribute
an unmasked value. It reads all such inputs before storing the low
XMM and clearing the high YMM. Integer lane moves preserve signaling
NaN payloads, EFLAGS and MXCSR. Register forms can extend a group.
A memory form can only start one. The builder checks up to seven
words per register insert plus every cancellation exit before appending.

Build the signed Release fixture without a generated header.

```sh
cmake --build build --target cold_insertps_test cold_vex_test
ctest --test-dir build -R '^cpu\.(cold_insertps(_oracle)?|cold_vex|continuous_fex_insert)$' --repeat until-fail:2
env PS5_FEX_AOT_CACHE= PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_CONTINUOUS=1 \
    PS5_FEX_PRIMARY=1 PS5_FEX_PREFIX_POLLS=1 PS5_FEX_TIMING=0 \
    build/cold_insertps_test --benchmark
```

The direct test checks all 256 controls on five register layouts and
three memory layouts, including aliases and high registers. It also
checks malformed instructions, missing and fenced last bytes, dirty
inputs, and every cut of a 14-insert stream that exceeds one emission
buffer. The full-engine test compares Unicorn with the cold and checked
routes across service boundaries, including a masked-out fault.

### Synthetic timing

The signed Release stress fixture loads two YMM registers, executes
128 consecutive register inserts, stores one YMM, then traps. Each
timed run checks the final YMM against Unicorn outside the timed
interval. A separate `--diagnose` run attributed 128 checked compiler
starts at `479fc4ba` to VINSERTPS. The new route took 11 native calls
including 9 groups, with 131 native guest charges plus INT3 and no
checked calls. The control took 3 native and 128 checked calls.

Each mode used one warm-up pair and 15 alternating pairs of fresh
processes on a shared host. Times are median thread CPU microseconds.
Warm values use the median of each process's 31 repeat visits.

| PS5_FEX_TIMING | First before | First after | Warm before | Warm after |
|---|---:|---:|---:|---:|
| 0 | 16,249.375 | 31.584 | 7.458 | 1.041 |
| 1 | 15,667.000 | 26.250 | 7.458 | 1.042 |

Both measurements improved in all 30 pairs. This long sequence caused
the checked compiler to emit 1,916,160 bytes for overlapping suffixes.
The new native stream used 5,108 bytes. Application benefit depends on
the actual sequence lengths and requires a matched replay.
