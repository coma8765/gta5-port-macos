# First-touch MOVSXD (#1165)

A reached `REX.W 63 /r` with a memory source has a four-byte input and a
64-bit destination. A single memory leaf uses the existing address recipe,
including SIB and RIP-relative forms. It resolves the full read before any
architectural change. Aligned loads emit `LDAR W8,[X1]` then `SXTW X8,W8`.
Unaligned loads copy the same four bytes under the existing acquire rule
and sign-extend the result. Both preserve flags and commit one instruction.
An unavailable grant returns to checked execution at the original PC.
Register sources use the same 32-to-64-bit extension. Missing REX.W and
unsupported prefixes stay checked. See [other widening moves](cold-first-touch.md#widening-moves-1165)
for register semantics and the mixed-loop test.

## Correctness

Build the signed `cold_movsxd_test` target under the
[first-touch configuration](cold-first-touch.md), then run

    ctest --test-dir build -R '^cpu\.cold_movsxd$' --repeat until-fail:2

One test compares the guest state with Unicorn for four values across
six addresses, including an unaligned source, three page crossings and
the last four bytes of the mapping. It covers each instruction budget
cut, a flag-dependent branch and four faults. A second check inspects
the native bank before any checked recovery. It covers aliasing, high
registers, indexed and RIP-relative operands, cancellation, a GPU fence
and revocation, an incomplete fetch and declined forms.

## Synthetic comparison

Use `cold_movsxd_test --bench` with primary continuous FEX, prefix polls,
an empty AOT cache and `PS5_EXPERIMENT_ARM_COLD=1`. The same Release test
object was linked separately against the library at `870aec51` and the
one with this lowering. Both executables were signed. The shared-host
comparison used one warm-up pair, then 15 pairs alternating order for
each timing mode.

Each process warms up once, then runs nine loops of 4,096 MOVSXD loads
from one read-only address, each followed by SUB and JNZ. The thread CPU
measurement covers one loop to INT3. Each cell gives the median of the
15 process medians. The native path was faster in all 15 pairs in each
mode.

| Thread CPU per loop | Before | With MOVSXD |
|---|---:|---:|
| PS5_FEX_TIMING=0 | 391.000 µs | 75.333 µs |
| PS5_FEX_TIMING=1 | 405.625 µs | 75.125 µs |

Over nine warm loops, checked calls fell from 36,864 to zero. The native
owner retired 110,592 instructions, up from 73,728. Reference calls were
zero in both cases. These loops isolate one data dependency and exclude
guest startup and presentation. Application improvement requires a
separate matched replay.
