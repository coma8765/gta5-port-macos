# Inspect an indexed GPU submission offline

Use this tool to reproduce the first rejection in a saved PS5S v1 command stream and inspect what comes after it. The standalone packet scan requires a joined stream containing an indexed draw. To inspect shader programs in an executable, use [offline shader analysis](analyze_shaders.md).

## Try a generated case

Run the following from the repository root with Python 3.9 or newer, a C++20 compiler and zlib. This creates a 24-packet input for [#1538](https://github.com/coma8765/gta5-port-macos/issues/1538). No game files or GPU are required.

```sh
tmp="$(mktemp -d)"
python3 -B tools/test_analyze_gpu_submission.py --write-synthetic "$tmp/case"
python3 -B tools/analyze_gpu_submission.py "$tmp/case/frame.ps5s" \
  --link "$tmp/case/link.bin" --repo . --out "$tmp/report"
```

The fixture splits at word 44 after four events. All three native checks should pass with the original link. The 47-word scratch sequence starts at word 107. A new compute bank at word 154 changes slots 8 through 11 before the dispatch at word 170. Omitting the link leaves the native probe with only a flat projection, which fails the scratch ownership check.

The generated data reproduces packet ordering. It supplies no shader binaries or live resource mappings. The separate `runtime.scoped_indexed_compute` and `indexed.compile` tests supply generated resources for execution and graphics compilation.

## Supported restores

The indexed route accepts one zero-address, zero-pair SH list in pair mode `0x80000000` immediately after the ordered events `0x407`, `0x410`, `0x2e`, `0x2c`. Zero or more direct writes within individual user-register banks may follow. A complete scratch sequence must come next. The empty list leaves all bindings unchanged and never supplies a program. The existing empty CX exception applies only at word zero.

A delayed dispatch needs a nonempty SH table and a complete 14- or 16-slot compute bank before the events. A replacement bank after scratch must have the same width. The independent two-segment compiler accepts a jump immediately after the event group. Later draws and dispatches retain their original logical offsets.

## Check a local capture

```sh
python3 -B tools/analyze_gpu_submission.py "$CAPTURE" --out "$NEW_DIR"
```

- With no native option the Python scanner validates the PS5S header, ranges, counts and CRC, then advances by complete type-3 packet lengths. It stops at malformed boundaries and never searches payloads for opcodes.
- Add `--repo .` to compile the C++ probe in a temporary directory from this trusted checkout. For repeated checks use `--probe build/tests/indexed_preflight` after building the target below. The probe calls the project's decoder and planner. It starts no renderer or shader compiler.
- With no split option the scan uses the joined commands. With `--root-words N`, N includes the root's final 14-word jump. The logical split at N minus 14 is only a hint. For an original two-segment stream, use `--link PATH` instead to supply the saved 56-byte little-endian jump. Do not infer a link from scratch labels.
- Omit `--out` to print only Markdown. A new output directory receives `report.md`, `analysis.json` and `packets.csv`. Existing paths are refused. Keep local reports private. They omit raw payloads, resource bytes and guest addresses but include packet structure and the capture digest.
- A completed scan returns 0. With `--strict`, findings, unclassified headers or native rejections return 1. Invalid input and setup errors return 2.

## Diagnose image ownership

The packet checks can be combined with the runtime checks behind `invalid_scoped_image_input`. A capture alone lacks the live mappings, reservation boundaries and staged writes. Use a saved trace from the same execution.

```sh
python3 -B tools/analyze_gpu_submission.py "$CAPTURE" --ownership-log "$TRACE" \
  --probe build/tests/indexed_preflight --all-findings --strict --out "$NEW_DIR"

python3 -B tools/analyze_gpu_submission.py --session "$SESSION" \
  --probe build/tests/indexed_preflight --all-findings --strict --out "$SESSION_REPORT"

python3 -B tools/analyze_gpu_submission.py --ownership-log "$OLD_LOG" --out "$TRACE_REPORT"
```

- For a linked capture, supply the original `--link` with the first command. The tool requires a unique match on the queue, sequence and SHA-256 hashes of the encoded PS5S and any physical link. A length hint cannot establish link identity.
- A session scans its directory and immediate child directories for `*.ps5s` and `*.ps5s.preflight`. It uses a sibling `<capture>.link` or, for a single capture, `link.bin`. It prefers `ownership.log` over `live.log` in each directory, falling back to the session log. An explicit `--ownership-log` overrides those choices. Report numbers describe file ordering only. Ownership mode also accepts indexed dispatch-only jobs.
- The session index links to each submission. Each ownership report adds `ownership.csv`, `rejections.csv` and `unresolved.csv` to the Markdown and JSON. Capture reports also contain `packets.csv`. The range reference is local to one job. In the current runtime the ordinal counts checks and both DCC planes share an ordinal.
- **Observed** means a guard ran and rejected an input or target. **Predicted** means a recorded range satisfies a possible failure condition. For example, two readable mappings can cover a vertex buffer while failing the single-owner check in `ordered_source`. A complete earlier staged image may supply the read. By default the rejection list includes each observed event and the first prediction per job. `--all-findings` includes every prediction. The range table always retains each candidate.
- A `matched` status confirms an association and complete records for the checks collected. A rejection can occur in a matched job. An `incomplete` result means records are missing or malformed. A `trace_only` result describes an unverified log. An `unavailable` result means no unique association or no records. A legacy error string by itself cannot identify a specific guard. With ownership analysis requested, `--strict` also returns 1 for any rejection, prediction or status other than `matched`. Invalid captures and setup errors return 2.

### Record a future indexed job

Build the updated `ps5_live` target and pass the following environment to the process that runs the indexed journal. Use a fresh directory outside the repository.

```sh
export PS5_GPU_OWNERSHIP_DIR="$(mktemp -d)"
```

By default the runtime saves only jobs that hit an image guard. For short controlled runs, `PS5_GPU_OWNERSHIP_ALL=1` also keeps successful jobs and can consume substantial disk space. Unset both variables after recording. Each job gets a private directory with `job.ps5s`, `ownership.log` and, when available, `link.bin`. Capture files can contain guest data. Keep the entire session and its reports private.

The log starts with `INDEXED_JOB`. It records `IMAGE_RANGE` facts at use, `IMAGE_PAIR` for DCC layouts, `IMAGE_GUARD` or `IMAGE_TARGET` for actual rejections, and `IMAGE_SCAN_END` at journal teardown. `IMAGE_UNKNOWN` marks missing evidence, including an interrupted scan or unsupported link. The recorder caps range ordinals at 16,384 per job. The reader accepts up to 128 MiB and 200,000 records per log. Recording is best effort and preserves the original exception. Checks beyond a live rejection remain unobserved. No launch or replay of the game is performed by the Python command.

## Interpret the results

The optional probe checks `IndexedCommandChain::compiler_tail` when given the physical link. If that route fails, it labels any further planner checks as joined. A joined projection can misrepresent physical scratch addresses. Each native pass reports only its first rejection. A second pass using captured resources runs when the chain was accepted or snapshots are present. This cannot reconstruct a live inventory.

The Python scan continues past a planner rejection to check barriers, scratch units, restores, draw limits and launch patterns. It compares only direct writes to identical register ranges. An apparent constants descriptor match is a shape check. Confirm the effective program, its resources and actual launch order separately. Missing snapshots and flat address mismatches do not establish a live fault.

CSV offsets count 32-bit words from zero. The checks column identifies findings on each packet. JSON includes the dispatch list and evidence for each finding. Static predictions track the supported patterns in `scoped_indexed_plan.hpp`, `scoped_indexed_segments.hpp` and `scoped_delayed_grid.hpp`.

## Tests

```sh
python3 -B tools/test_analyze_gpu_submission.py
python3 -B tools/test_gpu_ownership.py
cmake --build build --target indexed_preflight
ctest --test-dir build -R '^gpu\.analyze_(submission|ownership)$' --output-on-failure
```

Use a configured build with `BUILD_TESTING=ON`. CTest supplies `INDEXED_PREFLIGHT` to run the native checks. The standalone Python suite skips those checks unless the variable points to a built probe.

On a macOS CPU build, build the `scoped_image_trace_test` target and run `ctest --test-dir build -R runtime.scoped_image_trace --output-on-failure`. This exercises all twelve image guards with generated mappings and checks the resulting session reports.
