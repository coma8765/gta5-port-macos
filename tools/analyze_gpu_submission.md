# Inspect an indexed GPU submission offline

Use this tool to reproduce the first rejection in a saved PS5S v1 command stream and inspect what comes after it. It requires a joined stream containing an indexed draw. To inspect shader programs in an executable, use [offline shader analysis](analyze_shaders.md).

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

## Interpret the results

The optional probe checks `IndexedCommandChain::compiler_tail` when given the physical link. If that route fails, it labels any further planner checks as joined. A joined projection can misrepresent physical scratch addresses. Each native pass reports only its first rejection. A second pass using captured resources runs when the chain was accepted or snapshots are present. This cannot reconstruct a live inventory.

The Python scan continues past a planner rejection to check barriers, scratch units, restores, draw limits and launch patterns. It compares only direct writes to identical register ranges. An apparent constants descriptor match is a shape check. Confirm the effective program, its resources and actual launch order separately. Missing snapshots and flat address mismatches do not establish a live fault.

CSV offsets count 32-bit words from zero. The checks column identifies findings on each packet. JSON includes the dispatch list and evidence for each finding. Static predictions track the supported patterns in `scoped_indexed_plan.hpp`, `scoped_indexed_segments.hpp` and `scoped_delayed_grid.hpp`.

### Register table coverage

For each valid CX, SH or UC reference, `table_coverage` counts `covered` only when the same submission supplies every requested byte. Resources can appear in any descriptor order. Adjacent guest ranges can split a register or value at any byte. The scanner reads in increasing address order and applies repeated SH writes in pair order. A gap of even one byte means `not_captured` and no pairs from that table are applied. Overlapping buffers invalidate the submission.

Coverage describes stored bytes. It does not establish a matching program or a successful reduction. The compute capture check charges every valid reference against its 1 MiB table budget, including repeats. Once exceeded, register evidence stays unknown.

### Compute capture evidence

A recognized launch can still fail during live input capture. Each JSON dispatch has a `layout` object with the observed `COMPUTE_PGM_RSRC2` value and its packet offset, observed program pair presence, observed user slot count and the last offset where register evidence became uncertain. The analyzer folds direct writes and complete SH tables in packet order. It does not read guest memory. A missing table, unresolved child call or unclassified packet discards prior evidence.

The `status` field predicts the input capture route. The `copy`, `buffer`, `image` and `program_only` routes still require live shader and operand checks. A dedicated `feedback` copy skips this guard. Missing evidence is `unknown` and does not fail `--strict`. A predicted `unsupported_indexed_compute_layout` finding at the dispatch is separate from the native planner result and does fail `--strict`.

## Tests

```sh
python3 -B tools/test_analyze_gpu_submission.py
cmake --build build --target indexed_preflight
ctest --test-dir build -R '^gpu\.analyze_submission$' --output-on-failure
```

Use a configured build with `BUILD_TESTING=ON`. CTest supplies `INDEXED_PREFLIGHT` to run the native checks. The standalone Python suite skips those checks unless the variable points to a built probe.
