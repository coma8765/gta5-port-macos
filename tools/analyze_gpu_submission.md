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

The fixture splits after four events. An empty SH table and three user-register writes precede scratch synchronization. A changed compute bank follows it. The current independent compiler route and joined preliminary scan both reject word 44 for different reasons. The fixed dispatch offset lands at word 91 inside a register write. The actual dispatch is at word 170. The register comparison shows which slots would be lost by ignoring the update.

The generated data reproduces the packet layout only. It supplies no shader binaries or live resource mappings.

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

CSV offsets count 32-bit words from zero. A check such as `paired_offset@91` belongs to the packet containing that word. JSON includes the dispatch list and evidence for each finding. Static predictions track the supported patterns in `scoped_indexed_plan.hpp`, `scoped_indexed_segments.hpp` and `scoped_delayed_grid.hpp`. Update these expectations as the shared implementation evolves.

## Tests

```sh
python3 -B tools/test_analyze_gpu_submission.py
cmake --build build --target indexed_preflight
ctest --test-dir build -R '^gpu\.analyze_submission$' --output-on-failure
```

Use a configured build with `BUILD_TESTING=ON`. CTest supplies `INDEXED_PREFLIGHT` to run the native checks. The standalone Python suite skips those checks unless the variable points to a built probe.
