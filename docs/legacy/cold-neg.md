# Register NEG and accumulator immediate arithmetic (#1165)

The cold owner handles 32- and 64-bit register NEG, immediate TEST
(`F7 /0` and `A9`) and accumulator ADD, OR, AND, SUB, XOR and CMP.
The previous arithmetic decoder already handled the corresponding
register `81` and `83` encodings. The accumulator form consumes a
four-byte immediate and ignores REX.B. REX.W sign-extends that immediate
to 64 bits. A 32-bit destination clears the high half except when CMP
or TEST leaves the register unchanged.

NEG reads the original operand into X9 and subtracts it from zero into
X10. This lets the existing subtraction flag code recover a zero left
operand modulo the selected width. Carry means a nonzero input. Overflow
means the most negative signed value. Resident loops retain the same
operands for flag publication and test X10 for zero at a backedge.
The shared signed immediate helper takes one or two ARM words, using
MOVN for negative inputs. ADC and SBB still need an incoming carry.
The new forms leave those operations, memory NEG or TEST, narrow NEG,
unsupported prefixes and short fetches to checked execution.

Run `cpu.cold_neg` for all REX settings and register aliases against
a separate integer model, then the arithmetic and flags differential
against Unicorn with and without a budget cut. `cpu.cold_optimizer`
compares a promoted NEG loop with its baseline, including stop PCs
and partial budgets. `cpu.cold_admission` and `cpu.cold_forms` now
use TEST AL,AL as the checked control.

For a diagnostic timing, run the signed `cold_neg_test --bench` with
the CTest environment, memory clocks off and no C8 observer. The same
fixture was linked once with the prior compiler from `deafd102` and once
with this change. A 4,096-element 32-bit scan loads, negates, masks and
adds into a 64-bit checksum. Each run verifies the result and exit.
After one warmup, 31 samples in each order gave the following thread CPU
times on a shared host.

| Order | Previous median / p95 (µs) | Native median / p95 (µs) |
|---|---:|---:|
| Previous first | 757.7 / 774.0 | 88.6 / 92.6 |
| Native first | 675.7 / 691.2 | 88.6 / 94.7 |

Checked calls fell from 8,192 to zero per scan. Native charges rose
from 16,384 to 24,576 with no promotions. This isolates the two checked
handoffs per element. It does not predict application frame time.
