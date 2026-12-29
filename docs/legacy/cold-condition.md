# Register CMOVcc and SETcc (#1165)

The native cold owner evaluates the predicate with `integer::cond`,
using the same materialized guest flags as a conditional jump. The
otherwise unused operand in X1 carries zero or one. The leaf can reuse
it after another flag-preserving instruction with the same predicate.
Arithmetic requires a fresh leaf before a conditional write. This also
keeps X1 distinct from a host RAM grant in a fused load. A loop that
consumes an entry predicate returns to the owner on each lap, so C9
cannot reuse stale flags.

CMOV reads both original registers before selecting a value. A 16-bit
move replaces the low halfword. A 32-bit move zero-extends the selected
value even when the old destination wins. SET writes exactly one byte
and selects AH through BH only when no REX prefix is present. Memory
forms remain checked, including the read for a false memory CMOV.

Run `cpu.cold_condition` twice. It checks all 16 predicates over the
32 combinations of CF, PF, ZF, SF and OF, partial-register aliases,
straddling fetches, refusals, a changing loop predicate and budget cuts.
The signed `cpu.cold_cmov_oracle`, `cpu.cold_setcc_oracle` and
`cpu.cold_cmovram_oracle` tests compare results, flags and memory
faults with Unicorn. The existing checked shift control remains separate.

For a diagnostic run, use `cold_condition_test --bench` with its CTest
environment. One warmup and 31 timed batches on a shared arm64 host
compared the same fixture linked with the prior compiler at `479fc4ba`
and the native extension. Each batch alternated the predicate 4,096
times, selecting and adding one of two values and writing a byte.

| Launch order | Previous median / p95 thread CPU (µs) | Updated median / p95 (µs) |
|---|---:|---:|
| Previous first | 840.5 / 900.6 | 132.5 / 132.6 |
| Updated first | 847.0 / 911.9 | 130.7 / 134.7 |

Checked attempts fell from 12,288 to zero per batch. This loop deliberately
uses three conditional instructions per iteration. The extra predicate
test also runs on unrelated leaves. In a separate short comparison of
ten synthetic loops without conditional writes, summed medians rose
about 1.3% untraced and 0.5% with tracing. Application impact needs
an independent replay.
