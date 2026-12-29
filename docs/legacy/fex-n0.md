# Private N0 trace for native execution research

N0 records the order of admitted checked blocks in a single-owner diagnostic build. Use only authorized local inputs. Run in a fresh private directory. The site table contains guest code and addresses. All intermediate files, binaries, logs and private graphs must remain out of Git. A 120-frame run can consume over 1.7 GB. Use a separate FEX prefix because this changes a virtual interface and generated code. Default builds omit the extension.

Build a fresh Release runner with the checked continuous FEX configuration from docs/legacy/fexcore.md. Enable PS5_FEX_BUILD_N0=1 before running experiments/fex/build.sh. Use the prefix-polling 1,024-charge primary mode with detailed timers, packed budgets, no plan cache and no other profiling. Set PS5_FEX_N0=1 only for the diagnostic launch via tools/fex_bench.py. Supply a matched scored Unicorn reference. Set --load, --skip, --frames, --marker and --dispatches for the selected replay. The launcher passes the preceding frame and inclusive final frame as PS5_FEX_N0_BEGIN and PS5_FEX_N0_END. Both are required for direct launches. It logs FEX_N0 and writes n0.json in place of gameplay.json. Never score diagnostic timing against an ordinary launch.

The private n0-sites.tsv contains consecutive zero-based publication IDs, decimal guest PC, decoded instruction count and hex bytes. Each little-endian n0-N.bin word is an ID in bits 9–31, the first-block marker of an ExecuteThread call in bit 8, and the actual executed prefix length in bits 0–7. The per-call n0-N.ns streams contain uint64 nanoseconds from ExecuteThread. The adapter checks the independent cursor against Entered and charges full linked predecessors, then assigns the remainder to the final block. An admitted block can retire zero. Runs with discrepant counters, excess lengths or nonstandard limits must be investigated.

Prepare FDE_TSV as sorted decimal start and exclusive end pairs in the guest layout, one range per line. Use - in place of FDE_TSV for a block inventory without function attribution. Use Python 3.10+ with NumPy and Capstone 5 installed. PRIVATE is a new analysis directory outside the repository.

```sh
set -eu
umask 077
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
python3 -B tests/cpu/test_fex_n0.py
python3 -B tools/fex_n0.py "$RUN" "$FDE_TSV" "$PRIVATE"
xcrun clang++ -std=c++20 -O3 tools/fex_n0_rank.cpp -o "$PRIVATE/rank"
python3 -B tools/fex_n0_functions.py "$RUN" "$PRIVATE" "$PRIVATE/rank"
```

blocks.jsonl uses zero-based FDE IDs with -1 for unknown. functions.csv and edges.csv add one, so zero means unknown. Ranking uses the first half of the frames (rounded up) by retired charge. Test counts use the remaining frames. N0 assigns a block to its entry range. For coverage requiring the entire block to fit, check the end independently. FDEs approximate functions. Calls are inferred from a fully retired final CALL and the next nonempty observation, and matched returns require the expected resume address and caller range. Tail transfers, service gaps, frame boundaries and callbacks can break reconstruction. Unmatched transitions reset the inferred stack. Nested totals overlap. Do not sum them.

The ns estimates allocate a dispatch's measured duration by its retired charges. Isolated time counts calls touching a single range, including zero-work calls. Only dispatches have direct clocks. The diagnostic changes code shape and timing. Operand counts use Capstone access metadata on classified retired prefixes. They exclude implicit memory accesses, unknown decodings and address-only LEA operations. They do not establish touched addresses, alias safety, or function purity. Prove those separately before integrating any native path.

For a held-out comparison against a static ARM owner, see [offline static coverage](static-coverage.md).
