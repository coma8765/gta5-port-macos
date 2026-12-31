# Offline shader analysis

Run this diagnostic outside the live renderer. It reads local inputs, uses the emulator's archive translators and can ask Metal to compile the resulting functions. It does not run guest code, draw a frame, alter a shader library or train a cache. Keep reports and artifacts private.

## Build and run

Use a recent Apple silicon Mac, Xcode with a C++23 compiler and Metal, CMake 3.22+, Python 3.9+ and a trusted local checkout of [AnyPS5 at the project revision](https://github.com/boykopovar/AnyPS5/tree/7251c7a862859da6026950850db2287ae027ba14). Set `ANYPS5_ROOT` to that checkout, `AW` to a local application image and `PRIVATE` to a private directory outside the repository. This standalone build uses the frontend sources directly and requires no game or emulator build.

```sh
cmake -S tools/shader_analysis -B build-shaders -DCMAKE_BUILD_TYPE=Release \
  -DANYPS5_ROOT="$ANYPS5_ROOT"
cmake --build build-shaders --parallel 3
ctest --test-dir build-shaders --output-on-failure
python3 -B tools/analyze_shaders.py "$AW" --out "$PRIVATE/static"
```

For a separate comparison with a trusted prepared v2 index whose capture, export and pack directories are intact, set `INDEX` to its `index.json`. Each source must pin a pack digest. The index names absolute directories, so use only your own trusted inputs.

```sh
python3 -B tools/analyze_shaders.py "$AW" --live-index "$INDEX" --out "$PRIVATE/with-index"
```

Use `--probe FILE` for a custom helper build and `--no-metal` to stop after direct translation. `--inventory-only` skips compilation. Extraction from an executable or image still requires the native reader. Use a new output directory for each run.

## Recognized inputs

* Explicit `.ffpfsc` or `eboot.bin` files use the project's content reader and loader. Only the active executable is inspected. The scanner recognizes named AMDGPU ELF sections, separate AGC header and code tables and length-prefixed `sgaProg` allocations. Tables can have repeated references and a reference to the exact padded end. Interior padding must be consistently zero or 0xcc. Final padding must be zero. Split geometry programs in named sections appear as `gs_front` and `gs_back`. They are decoded independently and require linking before IR or Metal translation. Other layouts, modules and runtime-generated shaders can be missed.
* Pass a `.ps5s` file explicitly to scan a resource snapshot. The [GPU submission reader](analyze_gpu_submission.md) checks the checksum, extents and resource separation. The shader analyzer requires a relocated header with a matching program register pair, a complete code resource at the specified address and a word-aligned end marker. It never follows guest pointers outside the snapshot. A command-only checkpoint has no shader inventory. A matching resource alone cannot establish that a draw executed.
* An unencrypted UE4 v9 `.pak` with a supported frozen index, or `GlobalShaderCache-SF_PS5.bin`, uses [extract_graphics.py](extract_graphics.py) and local `liblz4`. The analyzer includes pixel, primitive and compute allocations. Compute records require a bounded SH table, an unrelocated compute program register pair and a word-aligned end marker. The standalone graphics extractor still exports only pixel and primitive allocations. Signature scanning can miss records.
* For raw RDNA words use `pixel-*.bin`, `primitive-*.bin`, `vertex-*.bin`, `compute-*.bin` or the corresponding `.rdna` names. The limit is 512 KiB per allocation. Use `--stage` for explicitly named raw files. Directory scans discover recognized UE4 archives, global caches and stage-labelled raw files. They skip symlinks and do not assume that arbitrary executables are GPU code.

## Split geometry and pixel diagnostics

A front or back allocation alone is only decoded. A PS5S capture can also include a fused primitive registration and both original halves. The analyzer checks the header, code, resource registers and handoff within that snapshot before running linked IR for both wave sizes. See `geometry_links.csv` for verified pairs, `geometry_unlinked.csv` for missing or rejected evidence and `geometry_failures.csv` for failures after linking. Linked IR does not exercise Metal.

The raw pixel probe reports the inferred export format. A proven packed pair can share its format with an all-zero pair. Two zero words alone cannot identify the format. Ambiguous packed or partial exports require recorded render state. For generated tests, `shader_probe --no-metal --pixel-inspect - pixel-generated.bin` prints the write mask and generated source. Keep source output private. The batch protocol omits it.

## Compute call evidence

Pass a private `.ps5c` file explicitly. The opt-in `PS5_SCOPED_COMPUTE_REQUEST` diagnostic takes a new file path. On a ready direct compute queue it saves a single PS5S snapshot with a versioned header and SHA-256 over the commands, queue identity, sequence and resources. This catches accidental mixing of captures. Use only trusted local captures. A rejected caller may still yield a diagnostic. Capture does not imply execution.

The reader checks the queue plan, complete relocated compute header and allocation pairs, and initialized user registers. Only exact registered program starts are eligible. For each wave the pinned frontend traces the source of `s_swappc_b64`, checks the callee ends at a matching `s_setpc_b64` and builds the linked graph. Existing static calls take precedence. Missing allocations or unproven user pairs leave the call unresolved. Nested calls, cyclic callees, ambiguous extents and potential overwrites of call sources are rejected. Ordinary PS5S and standalone binaries never inherit another request's bindings.

With a testing build of the analyzer, run the generated checks or inspect an existing request with Metal disabled.

```sh
PS5_TEST_SHADER_PROBE=build-shaders/shader_probe python3 -B tools/test_shader_1663.py
python3 -B tools/analyze_shaders.py --no-metal --out "$PRIVATE/calls" "$PRIVATE/request.ps5c"
```

`compute_calls.csv` lists the caller allocation digest, dispatch digest, wave, call PC and evidence. Register numbers identify the first SGPR in each pair. A request row records the proven callee allocation size and digest after graph construction. Check the IR result separately for later failures. The generated reference checks the IR return address and a scalar value consumed by the caller without running guest instructions.

## Read the report

Start with `summary.json` and `sources.csv`. Completed means the selected checks finished for recognized inputs. `records.csv` gives source offsets, layout and allocation identity. `shaders.csv` reports one row per analysis context. Distinct compute requests for the same caller have separate rows. The unique shader count uses stage and SHA-256 of the allocation bytes. Shader IDs are local to a run.

1. `instructions.csv` counts decoded instruction forms across successful decodes. The pinned frontend builds IR in wave32 and wave64 using default inputs. Primitive programs use the vertex profile with user data base 8. Compute stops at IR. An `unresolved_call_target` means the frontend recognized a call but could not determine its destination statically. Both wave modes can flag the same shader.
2. `rejected_opcodes.csv` and `rejected_forms.csv` rank diagnostics. `translation_failures.csv` includes byte offsets when available. The independent direct Metal translator can stop at the first unsupported operation, operand or data dependency. `direct_opcode_candidates.csv` flags names absent from stage-specific source. Those are leads only. `unsupported_instructions.csv` and `unsupported_operands.csv` require explicit diagnostics. The views overlap.
3. `metal_compilation_failures.csv` lists compiler or entry-point failures. `blocked` means a preceding check failed, `unavailable` indicates no device and `skipped` marks a disabled check. `probe_errors.csv` isolates failures of the helper itself.
4. With `--live-index`, `live_coverage.csv` compares exact stage allocation hashes to saved draw resources. The audit checks the capture checksum, manifest and pack digests, ordered draw records and linked Metal library digests. The reported key count is taken from the index. The draw count includes repeated uses across every referenced pack. An observed shader has historical evidence for some bindings. An unobserved shader has unknown coverage. This test does not recompute runtime keys, exercise a cold compiler, create a pipeline or prove correct pixels.

For translated pixel programs, `shaders.csv` shows the required direct scalar input prefix in `user_words` and the number of 3D texture slots in `volume_textures`. These are binding requirements. Archive replay checks the initialized prefix and its fragment buffer slot. It accepts single-level linear RGBA8Unorm volumes with nearest filtering and clamp-to-edge on all axes. One snapshot must cover all slices, including row padding. Successful Metal compilation does not verify the resources, pixel values or display output.

Exit 0 means the requested checks completed. Exit 1 indicates missing inputs or incomplete checks, exit 2 indicates setup, usage or index verification errors, and `--fail-on-findings` selects exit 3 on a complete scan with shader rejections. Use `--help` for batching and timeout controls.
