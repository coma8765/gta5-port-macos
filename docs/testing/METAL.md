# Diagnose Metal rendering

Start with the [generated stream](GPU_REPLAY.md#generate-a-known-frame)
for command decoding. Follow the [draw path](../architecture/GPU_RUNTIME.md#how-a-draw-becomes-a-metal-pass)
when a draw is present but its output is missing, stale or different.
Keep private captures, shader packs, compiled libraries and logs outside
Git. Only use trusted compiler output. File hashes detect changes but
cannot establish its origin.

## Verify the ordered renderer

From the [Release build](../../README.md#build-and-test) on a Mac with Metal,
run these generated checks. They need no game files.

```sh
cmake --build build --parallel 4 --target gpu_observed_metal gpu_draw_profiles_fixture \
  gpu_realtime_pipeline_archive_test gpu_realtime_shader_cache_test window_shader_store_test
ctest --test-dir build --parallel 1 --no-tests=error --output-on-failure \
  -R '^(gpu[.](observed[.](compiled_artifact|ordered_frame)|realtime[.](pipeline_archive|shader_cache))|live[.]window[.]shader_store)$'
```

Confirm all five tests ran. A skipped device test leaves execution unverified.
The [ordered frame test](../../tests/gpu/ordered_frame.py) checks the selected
slot, pitch, registration and actual writer. The [artifact test](../../tests/gpu/compiled_artifact.py)
checks the link between a captured draw and its compiled stages.

When debugging a mismatch, follow the draw in packet order. Register writes
can be indirect. Treat an unknown register separately from a verified zero.
Preserve the bindings visible at the draw even if a later packet changes them.
Compare the attachment's allocation and writer version through the flip.
An address alone can refer to reused memory.

### Inspect an existing compiled capture

Set `FRAME` to a trusted live capture directory containing `frame.ps5s`,
`registration.json`, `export/frame.json`, `pack/pack.json` and referenced
resources. Full replay with a completion directory requires a matched live
receipt. Start with a plan to check the selected writer. For full replay,
save stdout as binary pixels and inspect stderr for failures.

```sh
probe=build/experiments/gpu/gpu_observed_metal
umask 077
run=$(mktemp -d) &&
  "$probe" --submission "${FRAME:?set FRAME}/frame.ps5s" \
    --ordered-plan "$FRAME/export/frame.json" --registration "$FRAME/registration.json" &&
  "$probe" --submission "$FRAME/frame.ps5s" \
    --ordered-frame "$FRAME/export/frame.json" --registration "$FRAME/registration.json" \
    --metal-pack "$FRAME/pack/pack.json" --completion-dir "$run/completion" > "$run/frame.rgba"
```

- The [probe](../../experiments/gpu/observed_probe.cpp) reports the failure
  stage and, when available, the packet word offset and zero-based draw index.
  To narrow a compiled failure, replace `--ordered-frame` with `--ordered-prefix`,
  insert the draw count after the registration path and omit `--completion-dir`.
  Choose a positive count up to 128 within the frame. Even a complete prefix
  is a diagnostic without pixel output. [Prefix replay](../../experiments/gpu/compiled_artifact.mm)
  rejects captures requiring sampled backings or initial attachments.
  Keep their receipts intact and use full replay instead.
- For a storage read that needs an external proof, supply the matching
  `--storage-proof FILE` for that capture. Preserve the compiler's original
  draw order, reflected resources, stage manifests and referenced files.
- To isolate the first stage pair, use `--submission FILE --first-draw
  --compiled-draw VERTEX.spv VERTEX.json FRAGMENT.spv FRAGMENT.json`.
  Append `--metal-pipeline DRAW.metallib TRANSLATION.json` to check the
  linked pipeline, or `--metal-readback` with the same two arguments to
  request pixels. A successful pipeline check alone cannot verify the image.

### Compare against the next live input

The optional [gameplay regression](../../tests/gpu/gameplay_replay.py)
uses [fixed inputs](../../tests/gpu/gameplay_replay.json) from Animal Well
submissions 1894–1897. Each has 105 draw offsets and 31 fragment module
hashes. Include the next receipt and six initial tiled attachments from
1898. If present, directory 963 also needs its matching storage proof.

```sh
python3 -B tests/gpu/gameplay_replay.py build/experiments/gpu/gpu_observed_metal \
  "${CAPTURES:?set CAPTURES}" "${NEW_OUTPUT:?choose a fresh output directory}"
```

The test compares six tiled outputs byte for byte, including padding, with
the next live submission's initial attachments. The full RGBA digest and
24-resource fingerprint are separate replay baselines. Only the six inputs
supply independent live comparisons. This test runs without a guest CPU.

## Check an optional archive decoder

The [Metal archive probe](../../tools/anyps5/replay.cmake) is independent of
the Automatic renderer. Use a separate directory, C++23 and an existing
local AnyPS5 checkout at the [pinned decoder revision](../../tools/anyps5/decoder.cmake).

```sh
cmake -S . -B build-archive -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF \
  -DBUILD_TESTING=ON -DPS5_ARCHIVE_METAL=ON -DANYPS5_ROOT="${ANYPS5_ROOT:?set ANYPS5_ROOT}"
cmake --build build-archive --parallel 4 --target gpu_replay \
  archive_bindings_test archive_vertex_test archive_pixel_test
ctest --test-dir build-archive --parallel 1 --no-tests=error --output-on-failure \
  -R '^gpu[.]archive[.](bindings|vertex|pixel|draw)$'
```

The four tests cover decoding and a [generated draw](../../tools/anyps5/test_archive_replay.py).
For trusted local inputs, [extract_graphics.py](../../tools/extract_graphics.py)
takes a supported unencrypted package and a new output directory.
Pass that directory to `build-archive/experiments/gpu/gpu_replay DIRECTORY
--check-graphics` to scan candidate allocations. A signature match cannot
identify a runtime binding. A compiled row checks library creation and
function lookup. `--probe-graphics` instead takes a generated PS5S draw and
returns an 8 × 8 RGBA32Float readback. Neither operation retires a game frame.

For a generated single-triangle draw, `gpu_replay DRAW.ps5s --probe-graphics-counter ADDRESS`
allocates a fresh zeroed four-byte counter. Supply a decimal, aligned address
outside all captured ranges. SRSRC selects a four-word descriptor at s[4n:4n+3]
within the initialized pixel user registers (at most 32 words). That group
must match the address exactly with stride 4, one record and control
`0x1014fac`. Both scalar and byte offsets must be zero. Only a single index-zero
atomic add with constant moves, waits and color export is supported. GLC
requires an immediate full VM wait. The completed output starts with the
little-endian counter followed by the usual pixels. Atomic lane order is
unspecified. The command never modifies the input file or guest memory.

Two other generated modes use the same address and output convention.
Both scissor the triangle to the single sample at (0, 7), so an uncovered
sample leaves the fresh output zero. Only one unguarded store is allowed.
The translator checks the destination and the index or coordinates.

* `--probe-graphics-buffer ADDRESS` accepts `BUFFER_STORE_FORMAT_X` with the
  counter descriptor above and an inline zero index. It returns a single
  unsigned word.
* `--probe-graphics-image ADDRESS` accepts full RGBA `IMAGE_STORE` to a
  linear 1 × 1 RGBA8Unorm T# with identity channels, one mip and 64-texel
  pitch. SRSRC selects eight initialized words starting at s[4n] within
  the 32 pixel user registers. Reserve a disjoint 256-byte aligned row.
  X and Y must each be zero, either moved directly or produced by plain
  `V_CVT_I32_F32` from a known +0.5 texel center. Each source channel
  must be exactly 0.0 or 1.0. After command completion the four RGBA
  bytes from the separate output texture precede the color readback.
  This control cannot authorize a sampled snapshot, a buffer load for
  the payload, or coordinates inferred from an unknown draw.

The separate [SPIR-V bridge](../../tools/anyps5/metal/execution.md) uses
`PS5_ARCHIVE_SPIRV=ON`. With `spirv-as` available, `gpu.archive.ballot`
exercises a generated vertex wave. `gpu.archive.readback` requires the
private validated modules selected by `PS5_ARCHIVE_CASES`. Report missing
fixtures separately from failed translation or execution.

## Diagnose shared-memory transfers

For a generated check of CPU reads after GPU publication, build
`uma_reads_test` and run `cpu.uma_reads`. The [read test](../../tests/cpu/uma_reads.cpp)
includes a partial overwrite. Two four-byte reads around a one-byte store
observe seven bytes of producer traffic but only four unique bytes.

```sh
cmake --build build --target uma_reads_test
ctest --test-dir build --no-tests=error --output-on-failure -R '^cpu[.]uma_reads$'
python3 -IB tests/runtime/test_uma_transfers.py
```

The [transfer analyzer](../../tools/uma_transfers.py) consumes completed,
instrumented realtime logs with outer-clock and publication records.
An ordinary picker log lacks these records. For an existing private log,
set `FIRST` and `LAST` to the measured return numbers. Include the final
drain. The tool's defaults describe a historical diagnostic interval.

```sh
python3 -IB tools/uma_transfers.py "${LOG:?set LOG}" --allocations \
  --first "${FIRST:?set FIRST}" --last "${LAST:?set LAST}"
```

- Capture costs belong to submission. Publication can occur on a later
  return. Check allocation generation, range, producer version and
  payload together. Generation zero means unknown ownership.
- `PS5_UMA_TRACE=1` enables transfer records. Adding `PS5_UMA_WATCH=1`
  tracks guest reads and can change execution routes. Missing read data
  differs from zero observed reads. Use uninstrumented runs for timing.
- In the [realtime path](../../experiments/live/progression.mm),
  `PS5_UMA_DIRECT=0` selects the staged flip control. Leave
  `PS5_UMA_INPUTS` and `PS5_UMA_RESIDENT` unset for the control. Shared
  inputs must keep the same allocation generation through completion.
  A resident output can still require a readback on a CPU access or drain.
  Compare conversion, upload and wait costs before attributing a speedup.
