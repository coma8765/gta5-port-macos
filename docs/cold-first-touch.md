# First-touch owner (#1125)

Enable `PS5_EXPERIMENT_ARM_COLD=1` in a generic Release arm64 build with
the checked FEX frontend, checked IR and vector support. Leave both
precompiled headers empty. The checked engine must be continuous and
primary. A linked program or an inversion study retains its existing route.
The compiler accepts no external ARM payload. A failed JIT allocation
reports `ARM_COLD_UNAVAILABLE` and leaves execution with checked FEX.

A session owns one 16 MiB MAP_JIT slab and a bounded index of 131,072
positive and negative records. Decode begins at a reached guest PC.
Each block ends at a transfer, data operation, service, unsupported
instruction or 16 instructions. Both halves of an instruction crossing
a page require immutable executable access. Publication copies only
compiler-generated words under JIT write protection and synchronizes
the instruction cache. The owner clears all entries before reusing space
on a text generation change. Exhaustion uses checked execution.

The supported subset includes 32/64-bit MOV, LEA, register and immediate
arithmetic, direct and conditional jumps and register JMP. A single
naturally aligned RAM operand uses the existing page-rights and GPU checks,
then an acquire load or release store. The owner reconstructs arithmetic
flags from the final definition. It leaves TLS, SIMD and FP state with
the existing engine. Finite requests retain their original poll cadence.
Unlimited native work checks cancellation at block boundaries.

The owner lends checked FEX one instruction at an unsupported PC. A refill
can retry the same PC. No progress and no new proof returns control to
the existing precise reference adapter. An INT3 advances the resume PC
exactly once. Cumulative `ARM_COLD` rows separate native charges, checked
attempts, memory denials and compile and publication time. Combine them
with `FEX_COMPILE` and `FEX_FRAME` for checked compiler and reference costs.
The optional trace sink receives monotonic intervals and miss reasons.

Build `cold_guest_test` and `fex_frontend_chain_test`, then run
`ctest --test-dir build -R '^cpu.cold_(guest|first_touch)$' --repeat until-fail:2`.
The fixture checks the disabled control, LAHF handoff, service resume,
direct loops, cancellation, SIMD continuity, invalid instructions, precise
faults, prefix cuts and a second-page rewrite. The direct-loop sample
covers 31 batches of 8,192 iterations. In a shared-host diagnostic the
initial test emitted three blocks (80 bytes) and recorded one negative
lookup, one checked attempt and one reference charge. The warm loop
retired 761,856 native instructions without further compilation or
checked calls. Application startup and frame costs remain unqualified.
