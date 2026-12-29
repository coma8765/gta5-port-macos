# Experimental native loop bridge

Use this only with the checked continuous FEX JIT on a single-owner guest with private ordinary RAM. The experiment is disabled by default. No title, hash, function number, address list or trace is required. It recognizes one 15-instruction counted complement-copy loop using the existing decoder. Matching is exact apart from validated operands. Other compiler layouts, the function prologue and epilogue, and other functions stay on the normal execution path.

Set PS5_FEX_CONTINUOUS=1 and PS5_FEX_PRIMARY=1 with the usual checked multiblock configuration. Keep training, N0 collection, coverage and plan caches separate. PS5_FEX_EXPERIMENT_INVERT selects the mode.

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

1. Use tools/fex_bench.py to score a Unicorn control with the chosen image, shader inputs, load marker, skip, dispatch band, lag and at least 120 steady frames. Use a fresh private directory per launch.
2. Run the same replay with --backend fexcore --reference pointing at that control. Collect shadow first. Inspect invert-shadow.json and require exercised=true and checks=chunks greater than zero before interpreting the experiment.
3. Collect profile, native, native, profile with the same binary and detailed timers. Then collect off and native with --counters-only. Keep the same runtime options across pairs.
4. Compare the scored directories. The tool checks the oracle, file hashes, normalized guest state, frame identities, steady guest work and binary identity. It requires complete, monotone experiment reports and matching terminal totals. A run with exercised=false provides no evidence of native coverage.

```sh
python3 -B tools/fex_compare.py "$ORACLE" "$SHADOW" "$A1" "$B1" "$B2" "$A2" "$OFF" "$FAST"
```

Each FEX_INVERT record carries sequence, mode, cumulative chunks, full iterations, guest charges, bridge ns, scoped checked calls, scoped FEX ns, checks, partial checks and declined header plans. FEX_INVERT_TOTAL repeats final chunks, charges and checks. The scoped sum includes plan checks, native execution, state updates and residual ExecuteThread time for calls starting in the region. Discovery, outer dispatch, reentry and calls entering through linked predecessors can fall outside it. Use CPU and wall time for the complete effect, including those transitions. The legacy fex_ns counter alone omits native work. Treat each launch as one observation. Keep raw inputs and results private.
