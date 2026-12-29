# Register IMUL on first touch (#1165)

With `PS5_EXPERIMENT_ARM_COLD=1`, the ARM compiler admits REX.W and
register-direct ModRM for 0F AF, 69, 6B and F7 /5. It sign-extends imm8
or imm32 before multiplying. Memory operands, other widths, extra
prefixes and truncated encodings keep their checked path.

```text
read both register inputs or a register and a signed constant
  -> MUL   X10 = low 64 bits    -> destination (RAX for F7 /5)
  -> SMULH X9  = signed high 64 -> RDX only for F7 /5
  -> compare X9 with the sign extension of bit 63 of X10
  -> set CF and OF together on mismatch
```

Saving both inputs before writing either result handles source aliases
with RAX and RDX. Checked FEX and Unicorn derive SF, ZF and PF from the
low half and clear AF. The native path matches those choices for the
architecturally undefined flags. The same low half drives a final JZ or
JNZ when a register loop is promoted.

## Checks

Build the signed Release fixtures and run them twice.

```sh
cmake --build build --target cold_imul_test cold_optimizer_test fex_imul_test fex_groupf7_test
ctest --test-dir build -R '^cpu\.(cold_(imul|optimizer)|continuous_fex_(imul|groupf7))$' --repeat until-fail:2
```

The first check compares every GPR and the arithmetic flags at the native
boundary against an independent signed 128-bit product. The second runs
the same 1,053 cases against Unicorn with JNO and PUSHFQ, including an
execution cut immediately after the multiply. A separate promoted loop
checks a final product of −2⁶⁴, with a zero low half and overflow set.

## Synthetic comparison

```sh
env PS5_FEX_AOT_CACHE= PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_PRIMARY=1 \
    PS5_FEX_CONTINUOUS=1 PS5_FEX_PREFIX_POLLS=1 PS5_FEX_TIMING=0 \
    build/cold_imul_test --benchmark
```

Each run executes 4,096 iterations of two register products, SUB and
JNZ. The signed Release builds used the same fixture and replaced the
cold compiler at `3cf0f24d`. Each process measured 31 calls to
`Engine::run` after one warm-up. The table gives the median of the
process medians across 15 alternating pairs per timing mode on a shared
host, excluding one warm-up pair.

| Thread CPU per run | Prior compiler | Native IMUL |
|---|---:|---:|
| PS5_FEX_TIMING=0 | 619.375 µs | 8.334 µs |
| PS5_FEX_TIMING=1 | 631.916 µs | 9.709 µs |

All 30 pairs improved. Each measured run retired 16,384 non-service
instructions. Checked attempts dropped from 8,192 to zero and reference
calls remained zero. Lowering both products allows a single register
loop with native backedges and promotion. This combined effect is
specific to the synthetic loop. A separate replay must measure frame time.
