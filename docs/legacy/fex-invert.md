# Experimental native loop bridge

The [live launcher](../../experiments/live/arm_launch.hpp) rejects nonzero
`PS5_FEX_EXPERIMENT_INVERT` settings. This experiment used the checked
continuous FEX JIT on a single-owner guest with private ordinary RAM. No title, hash, function number, address list or trace is required. It recognizes one 15-instruction counted complement-copy loop using the existing decoder. Matching is exact apart from validated operands. Other compiler layouts, the function prologue and epilogue, and other functions stay on the normal execution path.

The historical configuration used primary continuous multiblock execution
without training, N0 collection, coverage or plan caches.
`PS5_FEX_EXPERIMENT_INVERT` selected one of these modes.

| Value | Effect |
|---|---|
| unset or 0 | No discovery, bridge or reports |
| profile | Discover the header and time checked calls starting in the loop without altering dispatch |
| shadow | Execute on private scratch and compare to live FEX at the same charge boundary. Exclude timing |
| native | Execute eligible chunks directly on the imported CPU state and resume checked dispatch |

PS5_FEX_INVERT_PC optionally restricts discovery to one local hexadecimal PC without a prefix. Leave it unset for automatic discovery. An address cannot authorize execution. The adapter remembers the last matched header and revalidates code before use. A linked path that never returns at the header may escape discovery. A stale or pinned location can influence attribution. Use the work counters to confirm actual activity.

## Admission and verification

Admission requires a complete same-page pattern, safe stack slots and index, permitted ordinary pages, and disjoint source, destination and stack ranges. Each chunk ends within both data pages and the original deadline slice, with at most 68 iterations. Pending GPU work, tracing or alignment traps, retry state and stop or service addresses in the loop preclude native work. The checked engine handles the suffix of an interrupted iteration. The kernel samples cancellation per guest instruction before publishing private writes and reconstructs the precise retired prefix. No cached host pointers survive a reentry.

Shadow compares retirement, RIP, 16 integer registers, the six arithmetic flags, XMM and upper vector banks, MXCSR, the counter, input and destination. It handles a shortened checked return on refill or cancellation. A mismatch aborts the diagnostic. This check covers the predicted footprint. It cannot detect arbitrary unrelated memory corruption. Independently test instruction prefixes against Unicorn and compare full replay outputs.

## Replay procedure

The former runner used a scored Unicorn control with matching image, shaders,
marker, skip count, dispatch band, lag and at least 120 steady frames. The
shadow check required `exercised=true` and `checks=chunks` greater than zero
in `invert-shadow.json`. The timed order was profile, native, native, profile,
followed by off and native with counters only.

[The current tool](../../tools/fex_bench.py) reads logs offline. Compare existing scored directories with `fex_compare.py`. The tool checks the oracle, file hashes, normalized guest state, frame identities, steady guest work and binary identity. It requires complete, monotone experiment reports and matching terminal totals. A run with exercised=false provides no evidence of native coverage.

```sh
python3 -B tools/fex_compare.py "$ORACLE" "$SHADOW" "$A1" "$B1" "$B2" "$A2" "$OFF" "$FAST"
```

Each FEX_INVERT record carries sequence, mode, cumulative chunks, full iterations, guest charges, bridge ns, scoped checked calls, scoped FEX ns, checks, partial checks and declined header plans. FEX_INVERT_TOTAL repeats final chunks, charges and checks. The scoped sum includes plan checks, native execution, state updates and residual ExecuteThread time for calls starting in the region. Discovery, outer dispatch, reentry and calls entering through linked predecessors can fall outside it. Use CPU and wall time for the complete effect, including those transitions. The legacy fex_ns counter alone omits native work. Treat each launch as one observation. Keep raw inputs and results private.
