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
* For raw RDNA words use `pixel-*.bin`, `primitive-*.bin`, `vertex-*.bin`, `compute-*.bin` or the corresponding `.rdna` names. Split allocations also accept `gs_front-*.bin` and `gs_back-*.bin` with either extension. The limit is 512 KiB per allocation. Use `--stage` for explicitly named raw files. Directory scans discover recognized UE4 archives, global caches and stage-labelled raw files. They skip symlinks and do not assume that arbitrary executables are GPU code.

## Split geometry and pixel diagnostics

A front or back allocation alone is only decoded. A PS5S capture can also include a fused primitive registration and both original halves. The analyzer checks the header, code, resource registers and handoff within that snapshot before running linked IR for both wave sizes. See `geometry_links.csv` for verified pairs, `geometry_unlinked.csv` for missing or rejected evidence and `geometry_failures.csv` for failures after linking. Linked IR does not exercise Metal.

A raw front can run into padding or metadata after its terminal transfer. To check its boundary, extract the **complete original relative AGC header followed by the complete allocation** into one private binary file. Use the two ranges from a single verified resource record. Save the lowercase SHA-256 of this concatenation at extraction time. The digest detects changes after extraction. Only the extractor can establish common origin. Never reconstruct a pair from file names, order or nearby offsets.

Set `FRONT` to the full allocation, `RECORD` to the combined file and `RECORD_SHA256` to the saved digest. Compare both runs by stage and allocation digest.

```sh
python3 -B tools/analyze_shaders.py --no-metal --stage gs_front --out "$PRIVATE/raw" "$FRONT"
python3 -B tools/analyze_shaders.py --no-metal --stage gs_front --out "$PRIVATE/verified" \
  --front-record "$RECORD_SHA256" "$RECORD" "$FRONT"
```

Repeat `--front-record SHA256 FILE` for additional fronts in a mixed inventory and omit `--stage` for stage-labelled inputs. Each record must match a discovered front byte for byte. Unmatched, conflicting or malformed evidence stops the run. Fronts without evidence retain raw decoding. The probe accepts only a relative header up to 64 KiB, a single supported trailer section, checked alignment and padding, and a reachable terminal transfer to S6. It counts instructions through that transfer. `geometry_fronts.csv` records the evidence digest, declared executable size including any trailing code-end words, and transfer byte offset. The allocation size and digest in `shaders.csv` still cover all bytes. This check supplies no fusion evidence.

The raw pixel probe reports the inferred export format. A proven packed pair can share its format with an all-zero pair. Two zero words alone cannot identify the format. Ambiguous packed or partial exports require recorded render state.

For generated tests, `shader_probe --no-metal --pixel-inspect - pixel-generated.bin` prints each `sample SLOT IMAGE_SGPR SAMPLER_SGPR` before the write mask and generated source. A dash marks an absent or indirect descriptor. The batch protocol omits these details. Keep output from private inputs local.

With `BUILD_TESTING=ON`, the [Animal Well goldens](../docs/testing/SHADER_GOLDENS.md) use an opt-in `--golden` probe mode to compare IR, direct Metal source and binding digests. Only the Metal golden test requests offscreen draws. Normal inventory and compilation runs never draw.

For generated primitive fixtures, `shader_probe --no-metal --vertex-inspect STATE primitive-generated.bin` prints varying locations, masks and source. Use `-` for missing state. Otherwise supply a little-endian 64-bit program base (zero means unknown) followed by up to 32 little-endian 32-bit user words starting at s8. This is a single-fixture diagnostic. Ordinary raw allocations supply neither value. A computed address does not authorize a memory read. Run `python3 -B tools/test_shader_1693.py --probe build-shaders/shader_probe` to check relocation, shifts, arithmetic and exports without Metal.

Use `--no-metal --pixel-draws` with an explicit `.ps5s` input to check up to 128 reduced draws per snapshot. The analyzer retains the raw allocation result and adds a separate `pixel_draw_word_N` layout in `records.csv` for each matched draw at command word N. Follow its shader ID to `shaders.csv` for the requested export formats and physical write mask, or to `translation_failures.csv` for the rejection. Unmatched program addresses make the source partial.

The direct translator requires the draw's pixel program to match an exact registered allocation. It checks enabled masks, attachment base, dimensions and color info, and matches interpolation routes against the same draw's primitive exports. This establishes translation inputs only. It does not validate attachment storage or execution. IR still uses default inputs. Run inventory-only or live-index comparisons separately.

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

## Find the next graphics failure

Build the standalone probe above. Each invocation of `shader_progress.py` runs it with `--no-metal`, uses the pinned decoder and both IR passes, and preserves the first rejection from the direct translator. Run the second command after rebuilding a changed probe.

```sh
python3 -B tools/shader_progress.py --probe build-shaders/shader_probe \
  --out "$PRIVATE/before" "$PRIVATE"/primitive-*.bin "$PRIVATE"/pixel-*.bin
python3 -B tools/shader_progress.py --probe build-shaders/shader_probe \
  --against "$PRIVATE/before" --fail-on-regression --out "$PRIVATE/after" \
  "$PRIVATE"/primitive-*.bin "$PRIVATE"/pixel-*.bin
```

For larger sets, replace the positional files with `--manifest inventory.csv --root DIR`. Use a CSV with `shader_id,stage,sha256` and optionally `saved_resource`. The ID must start with `pixel-`, `primitive-` or `vertex-`. Each file must be named `<shader_id>.bin` and match the digest. Each report needs a fresh directory.

* `failures.csv` records actual failures. Generic lowering errors include the check's source filename and line for this build. `context.csv` shows nearby register definitions and enclosing forward EXEC branches. The last textual definition can differ from the reaching definition at a join.
* In `context.csv`, `local_path_status` is `local` when decoding yields a path from entry to the first visit to the stop. It is `unreachable` when the closed local graph has no such path, or `incomplete` when an indirect transfer or missing edge prevents a conclusion. The status is `limit` if a worklist path exceeds 128 distinct conditional edges. For a local result, `required_branch_edges` lists the outcomes common to every such path. A branch targeting the failing instruction can appear here even when the textual EXEC column is empty. Edges use byte offsets. `branch_input_writers` lists the last recorded writer for each condition input. It reports `entry` for no earlier write, `ambiguous` for multiple origins, and `unknown` for unresolved writes. These structural observations cannot prove runtime reachability, lane activity or descriptor validity.
* `steps.csv` separates the confirmed stop, later candidates and possible register consumers. PCs are byte offsets. Each candidate is a hypothesis. A stage's source may mention an opcode without supporting the specific form. Descriptor changes, guarded operations and vector waits use local instruction order. They cannot establish wave activity or captured memory contents.
* Register dependencies follow local branch edges, union possible origins at joins and clear overwritten words. `many` represents more than 24 origins. Unknown registers, indirect transfers, divergent lanes, memory aliasing and dynamic addresses limit this approximation. A downstream use alone is insufficient to predict another failure.
* `groups.csv` counts distinct allocations for each finding. The candidate counts overlap. `allocations.csv` compares stage and code digest with the previous report. `predicted_later` means a prior candidate matched the new stop at exactly the same PC and opcode. It does not prove the reason or runtime order. A later PC still counts as a failed translation.
* `--fail-on-regression` exits 3 for a lost passing phase, a missing baseline allocation, a newly blocked command reduction or an increase in snapshot shader failures. Check `regressions.csv` and `summary.json`. Input or probe errors exit 2.

### Replay a saved request offline

```sh
python3 -B tools/shader_progress.py --probe build-shaders/shader_probe \
  --snapshot "$PRIVATE/next.ps5s" --out "$PRIVATE/request-check"
```

Use one PS5S resource capture or one PS5C compute request. The existing reader verifies exact resource pairs and writes ordinary checks into `request/`. Only registered graphics allocations enter the additional trace. Compute requests keep their dispatch identity and IR results. Comparisons require the same snapshot digest. The PS5S command reduction is a separate diagnostic. A blocked reduction can leave valid standalone programs. A successful reduction alone cannot establish which program a draw used. Unframed PS5S submissions use the generic standalone release and acquire checks, including ordered barrier validation. If shader registration fails, the command exits with status 2 and reports resource and registration counts. For PS5S it also reports the command failure and word offset or the reduced draw count. No partial report is written.

For a live-origin PS5S on graphics queue 1, the probe checks the indexed display grammar when it finds a rendering wait or an indexed draw followed by a complete nonblank flip at packet boundaries. Look for `snapshot.indexed_display_plan` in `summary.json`. A plan lists the wait and draw word offsets and the number of decoded synchronization effects. Without a wait, the probe reports the planner's rejection and the failing word when available. Neither result changes the generic reduction.

For a straight indexed display pass of up to 128 draws, `program_pairs` lists the local primitive and pixel IDs from `request/records.csv` at each draw word. The probe checks the SH registers in packet order, full relocated header pairs and exact code allocations, then cross-checks the registration inventory. A missing or ambiguous pair, an overlapping synchronization write or an unsupported pass leaves `program_pairs` null for the entire plan. The matches describe the saved register state. They do not establish resource bindings, actual execution or presentation.

For image stores before the wait, the probe checks each dispatch in order against its compute registration, frozen register table, scalar input and dense image extent. Each output must be disjoint from the captured resources, command buffers, prior outputs and synchronization writes through the last draw. An unknown write range leaves `program_pairs` null. Even when this check succeeds, the probe keeps pixel resource inspection disabled for plans containing dispatches.

### Check a predicated call with queue history

A standalone submission can establish a predicate and still lack the incoming
graphics state needed by a depth draw. For an ordered capture, supply the
original stream directory and send the exact target submission on standard
input. Run the same check without history to distinguish submission-local
evidence from queue evidence.

```sh
build-shaders/shader_probe --no-metal --steps-submission \
  < "$PRIVATE/target.ps5s"
build-shaders/shader_probe --no-metal --steps-submission \
  --history "$PRIVATE/stream" < "$PRIVATE/target.ps5s"
```

Keep the journal and the numbered submission directories together, including
each frame and its range data. The probe checks the target against the journal
and validates the preceding queue records before using the inherited graphics
state. A changed, incomplete or unsupported prefix cannot prove a clean
context. For a failure in the target, the reducer reports the parent packet's
word offset. History errors can instead refer to an earlier packet or the
journal. Multiply a word offset by four to compare it with a byte offset.

After a checked depth child returns, the probe can verify a bounded sequence
of image and volume stores. An interior rendering wait requires a matching
display registration and a slot free of conflicting writes. Only that ordered
path can admit a second predicated call. Both calls must be nonrecursive.
The second call checks its inputs against the writes made before and after
the first call.

If a flip follows the second call, it must match the earlier wait and the
registered display slot. The probe checks both scratch barriers and the
closing releases through the end of the submission. The probe can also
use one such retired submission immediately before an indexed graphics
submission. It keeps the register state and checks for conflicting writes.
Earlier records must contain only synchronization and blank flips.

In that adjacent submission, the next rendering wait must name a different
registered slot on the same port. The probe checks the surface, register
tables, timestamp destinations and scratch barrier before it examines a
draw. It checks up to two indexed draws, including the registered programs,
index range, vertex inputs, texture and uniform reads. The second draw
needs fresh shader, user configuration and index setup. It can retain
context registers only if the attachment layout still matches. Only the
immutable programs and texture can be shared as draw inputs. The color
surface and separate mask must stay reserved for the same destination.

If the probe cannot establish the write set, it reports
`unproven_launch_writes` at the draw packet. After the second draw and its
register table, the probe can check a predicated call, its reset and the
matching flip. The call cannot use the draw inputs, display slots, written
planes or other reserved ranges. The probe checks the closing barriers and
releases without reading the old color contents.

Once both submissions retire, the probe retains their occupied ranges.
It can then check graphics submissions that restore the three user-data
banks and issue two timestamps and one immediate release. The command
buffer and all three releases need fresh storage. An intervening compute
submission can issue the same three releases without graphics register
writes. The probe checks its queue sequence, retirement, clock count and
storage against the reservations from both queues. It keeps the graphics
registers separate.

The next graphics setup can include a context restore between timestamps.
The probe checks the table and its owner before the rendering wait.
Neither a release nor queue retirement proves that the display has finished
using a flipped surface. Without that evidence, reuse stops at
`unproven_rendering_wait`. The standalone indexed plan remains a separate
check.

The number after `reduced` counts parent draws. A result of zero can include
a checked child draw. A later stop or a complete reduction is evidence of
static command validation only. Neither establishes execution or presentation.

### Optional bounded CPU capture

The following command executes guest CPU instructions. It requires an ordinary compatible native checkpoint made with the same binary, image, launch settings and host deadline. Diagnostic replay saves use a different identity. Use a new output file outside the source tree.

```sh
ps5_live "$IMAGE" --auto --native-checkpoint --checkpoint-load "$STATE" \
  --capture-next-submission "$PRIVATE/next.ps5s" --step-events 1000
```

This headless mode counts dispatcher events after restore. It collects the first supported single submission and its verified resources before queue acceptance, graphics staging or retirement. Reaching the event limit, encountering an unsupported multi-submit or failing resource validation stops the step. The mode cannot save a new checkpoint or combine with another capture. It leaves the input checkpoint unchanged. Repeating the same restore can encounter the same submission. Progress beyond that boundary requires an independently verified later checkpoint. Treat PS5S files as private guest memory.
