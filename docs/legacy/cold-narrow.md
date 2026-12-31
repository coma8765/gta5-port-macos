# Byte and word MOV in the cold owner

The first-touch compiler lowers memory and register forms of 88 and 8A,
and 66-prefixed 89 and 8B with a 16-bit operand. Address and segment
overrides, repeated prefixes and 66 followed by REX.W stay checked.
Any REX on a byte operation selects the low byte. Without REX, fields
4 through 7 refer to AH, CH, DH and BH.

## Memory transfers

Decode the address using the original registers and require a full-width
RAM grant before performing the transfer. The
emitted acquire load and release store use exactly one or two bytes.
A matching byte or halfword bank operation touches only that register
lane, even when the base or index is the destination. The unaligned
helper preserves the upper 48 bits on a word load. A missing second
byte, lost permission or pending GPU write returns to the checked
adapter before any change to guest memory, flags, PC or remaining work.

Build `cold_narrow_test` in the signed checked configuration. Run
`ctest --test-dir build -R '^cpu.cold_narrow$' --repeat until-fail:2`.
The direct test exercises all 8-bit REX patterns and supported 16-bit
register fields across aligned and split operands. It probes denial
before retry. A separate Unicorn comparison checks every budget cut,
a crossing instruction, a cross-page load and store, and a missing
second byte.

Use `cold_narrow_test --bench` with the same environment as
`tests/cpu/cold_narrow.py`. Each sample copies 4,096 elements in reverse
order via AL or AX. The timer covers the guest run through INT3.
Setup, register resets and output verification are outside the clock.

With a signed Release memory-statistics build on a shared M3 Pro, the
same fixture linked first against the previous compiler and then against
the narrow emitter. Each process ran a warm-up and 31 timed copies at
each width. These are diagnostic thread CPU microseconds per copy.

| Width | Previous median / p95 / max | Native median / p95 / max | First copy checked attempts |
|---|---:|---:|---:|
| Byte | 582.791 / 608.167 / 629.750 | 117.167 / 119.792 / 119.833 | 8,194 → 0 |
| Word | 624.666 / 646.000 / 658.709 | 117.750 / 130.167 / 131.875 | 8,196 → 0 |

The 8,192 ordinary accesses per native copy used two byte-loop proofs
or four word-loop proofs. The remaining accesses reused those grants.
The test does not establish application frame time or mapping CPU share.

## Partial-register moves and byte logic

Register-only MOV reads the selected source into W8 before updating
the destination. A byte or word bank store preserves all other bits.
Promoted loops use UBFX and BFI or BFXIL to perform the same operation
on resident registers. MOV preserves the prior arithmetic result in
X10 and its second operand in X9.

Byte AND and TEST accept an immediate via AL (24 and A8) or a register
(80 /4 and F6 /0). Both compute the exact zero-extended byte result in
X10. AND commits just that byte. TEST leaves the register unchanged.
The existing logical flag helper updates SF, ZF and PF, clears CF and
OF, and clears the architecturally undefined AF. Memory destinations,
truncated operands and unsupported group selectors stay checked.

Run `cpu.cold_byte_logic` to check all register fields, REX combinations
and byte values with six masks. A Unicorn comparison covers all 16
branch conditions and every instruction cut. `cpu.cold_optimizer` also
checks a promoted loop with a high-byte write and a TEST-controlled exit.

Use `cold_byte_logic_test --bench` with the environment in
`tests/cpu/cold_byte_logic.py`. The same signed Release fixture ran with
the owner at `3cf0f24d` and the updated owner, then in reverse order.
Each process warmed up once and measured 31 batches per case. These
shared-host numbers are median thread CPU microseconds per 4,096 trips.

| Loop | Before / updated | Before / updated, order reversed |
|---|---:|---:|
| Seven register instructions including JNZ | 1,195.708 / 8.666 | 1,087.542 / 8.708 |
| Same loop with indexed byte input | 1,858.750 / 88.375 | 1,850.459 / 84.375 |

Both cases removed 16,384 checked attempts per batch. The register
loop promoted for all 31 timed batches. The indexed loop remained in
two leaves, with one grant proof and 4,095 reuses per batch. The prior
owner needed 4,096 proofs. Memory statistics clock every proof and
amplify the measured difference. These fixtures provide no estimate of
gameplay timing.
