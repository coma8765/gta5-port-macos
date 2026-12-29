# Experimental static regions in the continuous FEX dispatcher

The static backend is disabled by default. A normal build includes no generated guest instructions. The optional bridge runs on the single engine owner and shares the checked dispatcher's current integer register bank, remaining budget, cancellation flag and stop addresses. Every entry validates its executable spans. Code mismatch, unrecognized PCs, missing permissions, executable data, partial backing or a cross-page operand leave the current instruction to the regular checked path. The dispatcher keeps all already retired instructions. Unsupported nodes end a region.

This is an experimental integer subset. It supports direct branches, direct calls, returns, register push/pop, selected integer moves, address arithmetic and comparisons. It does not implement memory read-modify-write, SIMD, floating point, indirect CALL/JMP, or all x86 encodings. Compilation of a seed can yield only a prefix. Linked CALL pushes the guest return address. RET reads a checked stack slot and requires an executable destination. The generated branch compares that actual PC against compiled continuations. A different executable return leaves the region with the actual PC. No guest value is invoked as a host pointer.

## Build privately

Use only authorized local code. The generated header and every binary containing it include guest bytes and addresses. Keep them out of Git, shared builds, caches and logs. The header is trusted C++ source. Generate it locally with the reviewed tool and use a fresh output path in a private folder. Do not compile third-party headers. Never load a generated binary into an ordinary release.

Use the checked FEX build configuration in [fexcore.md](fexcore.md) and a Python interpreter with Capstone 5. For a known executable range, provide its guest base and one or more entry PCs in that mapping. No profile is required. The input must be raw x86-64 executable bytes with a contiguous guest layout.

```sh
umask 077
python3 -B tools/fex_regions_aot.py --raw "$CODE" --base "$BASE" \
    --entry "$START" --output "$PRIVATE/regions.hpp"
```

Alternatively, use a [private N0 reduction](fex-n0.md) containing functions.csv and blocks.jsonl with the matching sorted unwind ranges. Selection uses the training column. The instruction bytes come from the entire captured inventory, so this is profile-guided and does not constitute an independent test of new code paths. Unsupported or unseen bytes end a path. Conflicting bytes invalidate the input.

```sh
python3 -B tools/fex_regions_aot.py --profile "$REDUCED" --fde "$FDE_TSV" \
    --roots 64 --limit 128 --output "$PRIVATE/regions.hpp"
```

The default profile filter retains graphs with a supported back edge or direct call and a return candidate. Use --all to inspect shorter candidates. The instruction cap applies per root. The compiler chooses the larger graph when an entry is shared. The runtime cache stores only a lookup hint. Relocating or updating an image may require regenerating the header. A mismatched span cannot authorize execution.

Pass the additional CMake option `-DPS5_FEX_STATIC_HEADER="$PRIVATE/regions.hpp"` in a separate private Release build and rebuild the runner. Leave PS5_FEX_EXPERIMENT_REGIONS unset or set it to 0 for control runs. Set PS5_FEX_CONTINUOUS=1 and PS5_FEX_PRIMARY=1. Use the checked JIT without plan cache, training, N0, coverage diagnostics or the separate inversion experiment.

## Verify before measuring

1. Run tools/fex_bench.py using a scored same-input Unicorn reference, the workload's own marker and dispatch band, and PS5_FEX_EXPERIMENT_REGIONS=shadow. The generated code predicts on private integer registers with a byte overlay. FEX executes live. Each positive prediction checks the actual retired count, RIP, 16 GPRs, six arithmetic flags and predicted memory writes. Refill or cancellation can cause a shorter return, which is re-predicted at the exact prefix. Unsupported mismatches abort verification. Shadow results go to static-shadow.json and cannot be scored as speed measurements. This does not check all guest memory or prove every entry was reached.
2. Compare off, native, native, off in separate processes using the same binary and flags. PS5_FEX_EXPERIMENT_REGIONS=native enables real execution. Use --counters-only to measure CPU and frame time with the detailed clocks disabled. Include all frames in the steady window. Compare the scored folders with `python3 -B tools/fex_compare.py "$ORACLE" "$SHADOW" "$A1" "$B1" "$B2" "$A2"`. The comparison is strict about work counters, so investigate any changed FEX/fallback routing independently.
3. Inspect exercised and charges before interpreting a speed comparison. An incompatible image may show zero work. Timed native FEX_STATIC ticks_ns includes candidate lookup, validation, execution and integer flag transfers. It excludes the outer dispatcher and later FEX reentry. Only whole-engine and frame comparisons include all transition effects. The existing native counter pools FEX and compiler work. The fex_ns clock by itself omits static execution.

FEX_STATIC records frame number, mode and cumulative chunks, charges, direct call edges, matched return edges, checked chunks, partial checks, declines and nanoseconds. Counts for linked edges include the transfer instruction even if the budget ends exactly there. FEX_STATIC_TOTAL repeats chunks, charges and checks at shutdown.

## Synthetic qualification

Use a separate checked build with BUILD_TESTING=ON, PS5_FEX_REGIONS_FIXTURE=ON and Python3_EXECUTABLE pointing at the Capstone interpreter. This option generates a synthetic nested-call fixture. It is mutually exclusive with a private header.

```sh
cmake --build "$TEST_BUILD" --target fex_regions_aot_test fex_regions_aot_shadow_test
ctest --test-dir "$TEST_BUILD" -R '^cpu\.(continuous_fex_regions_aot.*|static_codegen)$' --output-on-failure
python3 -B tests/cpu/test_fex_bench.py
```
