# First-touch MOV immediate stores (#1165)

With `PS5_EXPERIMENT_ARM_COLD=1`, C6 /0 writes a byte and C7 /0 writes
a word, dword or qword. REX.W sign-extends the encoded imm32 to 64 bits.
The decoder includes the immediate in the RIP-relative base. ModRM.reg
is an opcode extension, so it contributes no register input. Register
destinations and unsupported prefixes retain checked execution.

The owner computes the address from unchanged registers and requires an
ordinary writable grant covering every destination byte. A watched,
fenced or inaccessible page rejects the entire native store before
execution. An ordered ARM store uses DMB ISH with a plain STRB, STRH
or STR so unaligned RAM does not require STLR alignment. The native
store leaves GPRs and flags intact and consumes one instruction.

## Verification

Build the signed Release fixture with no generated header.

```sh
cmake --build build --target cold_store_imm_test
ctest --test-dir build -R '^cpu\.cold_store_imm$' --repeat until-fail:2
env PS5_FEX_AOT_CACHE= PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_CONTINUOUS=1 \
    PS5_FEX_PRIMARY=1 PS5_FEX_PREFIX_POLLS=1 PS5_FEX_TIMING=0 \
    build/cold_store_imm_test --benchmark
```

The direct compiler test checks all bytes before a checked handoff,
including a missing last byte, read-only or GPU-only pages, fences and
read watches after a successful grant. The Unicorn comparison covers
SIB aliases, split fetches, displacements, sign extension, flags and
seven budget cuts. Unicorn could commit a mapped prefix before reporting
a fault on the next page. The checked callback now decodes supported C7
memory stores, reads live address inputs and checks both pages only for
split stores. A denied suffix stops execution at its first bad byte.
Valid stores retain normal Unicorn callbacks. The end-to-end tests
require unchanged memory and the original RIP for missing and protected
suffixes, including a twelve-byte instruction spanning two code pages.

## First and repeated visits

Each pass resets one thread and runs 128 distinct stores to INT3, with
32 sites of each width. A separate `--diagnose` run attributed all 128
prior compiler starts to the matching MOV widths and counted one refill
retry without compilation. Native execution published 128 blocks on
the first pass, with zero checked calls or compilations on every pass.

The synthetic comparison linked the same fixture to the compiler at
`7dd03433` and to the updated compiler. Both signed Release builds used
the original checked callback and writable destinations. These timings
do not measure the separate checked fault correction.
Each timing mode used one warm-up pair then 15 alternating
pairs of fresh processes on a shared host. Warm values are the median
of each process's 15-pass median. All times are microseconds.

| PS5_FEX_TIMING | First CPU before | First CPU after | Warm CPU before | Warm CPU after |
|---|---:|---:|---:|---:|
| 0 | 1,388.542 | 181.500 | 120.334 | 113.917 |
| 1 | 1,354.250 | 183.792 | 127.875 | 119.417 |

All 30 pairs improved on both measures. With detailed timing off, prior
checked compilation took a median 982.805 µs and emitted 100,320 bytes.
Native code generation and publication took 45.373 µs. The compiler
clocks overlap execution and should not be added to CPU time. The
synthetic INT3 suffix limits compilation work. Application improvement
requires a matched replay.
