# Capture and replay GPU submissions

Build on Apple silicon using the [normal Release setup](../README.md#build-and-test).
Choose private paths outside the checkout. Captures, shader exports and rendered images
can contain proprietary data. Only replay trusted local inputs, especially compiled
Metal libraries.

## Development loop

Start before the producer of the first resource you want to investigate. Use a
[compatible CPU checkpoint](scoped-checkpoints.md) if available.

```sh
cmake --build build --target ps5_live gpu_replay --parallel
build/ps5_live "$GAME" --execute-scoped \
    --checkpoint-load "$PRIVATE/startup.ps5state" \
    --gpu-capture-dir "$PRIVATE/captures"

replay=build/experiments/gpu/gpu_replay
"$replay" "$PRIVATE/captures" --analyze-all > "$PRIVATE/analysis.jsonl"
"$replay" "$PRIVATE/captures" --render --output "$PRIVATE/frames-1"

# After editing the packet decoder, resource resolver or renderer
cmake --build build --target gpu_replay --parallel
"$replay" "$PRIVATE/captures" --render --output "$PRIVATE/frames-2" > "$PRIVATE/render.jsonl"
```

Use new directories each time. The live run can stop on an unresolved service
or unsupported GPU command. A finalized stream can still include the failing
submission. Inspect its `retired_at_capture` flag. A new decoder may successfully
replay that submission offline. A killed process can leave an incomplete journal
which the reader rejects. An empty capture means no submissions reached the hook.

The checkpoint flag is optional. A normal checkpoint-save trigger can end a capture.
The failure-search mode runs multiple passes and cannot share a stream. The legacy
`--capture-submission` and stream writer are mutually exclusive. The capture
session itself is never part of the CPU checkpoint. A later restore starts with
empty capture register history. Recapture earlier if inherited bindings are needed.

Both offline modes also accept an independent v1 `.ps5s` file, a directory
with `frame.ps5s`, or numerically named files or subdirectories in sequence.
For stream captures always pass the root directory. A loose file has no journal
clock observations. Existing single-file modes and raw output remain available.

## Reading the result

* Both modes write one JSON object per submission followed on success by a summary.
  Queue ID and sequence identify guest work. The index is global capture order.
* `--analyze-all` never executes commands. It inventories packet counts, recognized
  programs, descriptor formats, capture-time unresolved ranges and built-in decoder
  findings. For labels supplied by a prior retired synchronization submission,
  `label_dependencies` identifies
  its producer by index. A gap, overlapping observation or unknown write breaks
  that chain. Analysis never runs shaders to infer missing resources.
  Findings do not change exit status. Corrupt files yield errors and nonzero status,
  with further inspection only when the journal order is trustworthy.
  The scanner stops where packet lengths become untrustworthy, caps event probes
  and reports up to 1024 finding samples per submission. It cannot discover every
  instruction behind an undecodable program. A compiled Metal artifact can support
  work the built-in decoder flags.
* `--render` requires validated inputs and stops at the first error. Inspect
  `reason`, stage, offset and any address or operation in the error object.
  Earlier completed PNGs may remain after failure. Never count a partial run as
  a verified sequence. A successful compute, synchronization or blank flip can
  emit zero images. The `writes` list gives the guest address, byte count and
  CRC32 for each output range retained for later reads. It excludes display-only
  readbacks. Each completed image is an RGBA8 PNG named `frame-N.png`.
  The `image` object includes dimensions, `rgba_crc32` over tightly packed rows
  and `nonblack_pixels` counting pixels with any nonzero RGB channel, ignoring
  alpha. A nonzero count alone can describe an offscreen intermediate.
  Check `origin`, `image.registered_flip` and the actual PNG together. Generated
  controls can exercise registration checks but never provide live evidence.
  An offline image does not establish live presentation.

To locate the first candidate from a successful render, inspect the full summary
and match the **image** number to the PNG. Synchronization and compute submissions
do not increment that number. The following command prints no candidates for
blank flips, generated fixtures, unregistered targets or all-black readbacks.

```sh
python3 - "$PRIVATE/render.jsonl" <<'PYTHON'
import json, sys
from pathlib import Path
rows = [json.loads(line) for line in Path(sys.argv[1]).read_text().splitlines()]
if not rows or rows[-1].get("mode") != "render" or rows[-1]["failed_inputs"]:
    sys.exit("incomplete replay")
number = 0
for row in rows[:-1]:
    number += row["images"]
    image = row.get("image")
    if (row["origin"] == "live" and image and image["registered_flip"]
            and image.get("source") != "display_memory"
            and image["nonblack_pixels"]):
        print(f"submission {row['index']} -> frame-{number}.png")
        break
PYTHON
```

## Inspecting a mixed submission

Read `control.events` for predicate locations, indirect packet counts and
requested flips. The scanner follows both possible branches without evaluating
predicates. Nested register lists report the bank, guest address, pair count
and validation result. Unknown nested opcodes include the child packet offset. It limits nesting to eight levels, one million indirect words
and 4096 events. Check `control.truncated` and individual event reasons.
An observed backing range proves neither a completed write nor presentation.

For an unsupported mixed stream, use the submission's one-based `index`
and a zero-based dword `packet_offset` from `analysis.diagnostic_dispatches`.
The descriptor candidates are observations and may depend on earlier GPU writes.
For a recognized mixed dispatch, `static_inputs_validated` means the typed
decoder accepted the observed program, grid, descriptor layout and input
ranges. This check does not run the program, traverse a taken branch or
guarantee data-dependent bounds. Upload index and collision checks still
run during execution. A malformed program does not hide independent later
packet findings.

```sh
"$replay" "$PRIVATE/captures" --probe-dispatch 1 32
```

This diagnostic runs one direct dispatch with captured bytes. It follows
register setup across known barriers and reports the resulting range and
CRC32. It never consumes outputs from earlier dispatches.

To check dependencies within one submission, select its global index instead.

```sh
"$replay" "$PRIVATE/captures" --probe-compute 17
```

This probe applies ordered writes to a private copy, including register tables
and predicate sources. It checks earlier graphics records for a synchronization-only prefix.
It does not execute earlier mixed submissions. Use strict replay from the
producer to resolve inherited registers, writes or display ownership.
Missing release timestamps withdraw the affected backing from the probe.
Any later read then fails. Inspect `unavailable_timestamps`, barrier and
branch counts, write checksums and the exit status. The probe reports the
completed prefix even on failure. Both probes are diagnostic only. Neither
publishes writes, signals interrupts nor produces a verified frame.

### Mixed compute and display

Strict replay accepts a timestamp or label release followed by register
setup, supported compute dispatches, serial scratch barriers, full acquires
and qualified conditional work. It requires recorded time samples. Kernel
selection checks registered code and descriptors. The supported subset covers

* Metal image clears with a CPU packing check for single-texel RGBA8 UNORM,
  R32 UINT, RGBA8 UINT and RGBA16 FLOAT targets
* Metal fills with scalar verification of indexed 32-bit buffers and single-texel R8 UINT images
* Checked GFX10.3 to Metal translation for pitched RGBA8 UINT 3D uploads
  and the aligned single-texel tiled case

Strict replay carries register and instance state forward on the same queue
through verified mixed and synchronization submissions. Resource bindings
still need current bytes or a completed producer. Legacy renderers invalidate
the queue's register history. A taken depth-maintenance branch requires known
graphics history starting at serial 1 or at a recorded fresh graphics boundary,
with no pixel shader bound. The classifier validates push,
context reset, register tables, instance count, draw and pop. Only the
single-sample in-place pass without color writes, pixel shader or enabled
depth/stencil tests qualifies for no memory writes. Shader and user registers
survive the context pop. Unknown operations fail the transaction.

A registered rendering wait and matching flip may read an uncompressed
display allocation. Linear pitch and the tiled guest swizzle
are resolved at the request. The image is tagged `source: display_memory`.
This verifies the observed display bytes, without claiming a shader produced
them. The frame search above excludes these observations.

AnyPS5 tracks reuse tickets per display slot in `VideoOutDriver.cpp`. This
serial replay supports alternating two slots under one registration. It holds
the current slot until a successful flip to the other slot or a verified blank
for that handle. Waiting on the held slot, writing to it from any queue,
changing the registration or switching to a decoder without ownership
tracking fails before publishing the next frame. Asynchronous presentation,
arbitrary slot reuse and scan-out timing remain unsupported.

## Integration and limits

The scoped hook takes a private copy after the runtime has copied guest commands,
before executing them. Call `ScopedCapture::submit` at that point, forward the exact
timestamp samples through `clock`, then call `retire` only after success.
Pass the current VideoOut registration to `submit` if one exists.
When integrating with an executor that tracks graphics retirement in CPU
checkpoints, pass `video.fresh_graphics()` as the final argument only if it
proves that all earlier graphics work was synchronization only. Otherwise
leave the argument false. Starting a new recording does not reset guest state.
Record graphics suspension serials with `suspend`. Call `finish` on normal and
handled failure exits. The live runtime remains responsible for VideoOut, worker
scheduling and retirement. No host handles or register pointers are restored.

The design follows AnyPS5 revision `7251c7a862859da6026950850db2287ae027ba14`,
particularly AGC Execution's SubmissionCapture, FrameCapture and Pm4 code and
the RDNA instruction family decoder. The local implementation retains the existing
PS5S codec, guest mapping checks, register reducers and Metal pipelines.

* `stream.ps5gpu` v1 orders submissions, suspension, clock and retirement events.
  A late first submission on queue 1 may include a single `fresh_graphics`
  record before display or clock data. Replay and the ordered probe use this
  evidence only for the initial state. Later markers are rejected.
  An optional `display` record after `submit` contains the active
  VideoOut handle, width, height, two slot addresses, tiling mode, pitch and
  pixel format. It applies to that submission only. Older journals lacking
  this observation can still yield offscreen images.
  The final record checks the submission count and journal CRC. Per-queue serials
  may start mid-run. Each numbered directory holds a v1 `frame.ps5s` and a
  `ranges.bin` with little-endian 64-bit extra and missing counts, address/length
  pairs and inline data for extra ranges. CRCs detect accidental corruption.
  Limits include 65,536 submissions, a 16 MiB journal, 4096 ranges per list
  and an input budget of 1 GiB per submission, including the inline resources.
  Each range is limited to 128 MiB. Output and per-image limits remain separate.
* Capture follows known direct and indirect bindings, registered shader headers
  and code, vertex and index ranges, texture and target layouts, DMA and labels.
  Predicated indirect commands, known CMASK layouts and supported depth,
  stencil and HTILE planes are captured before execution. The recorder
  tracks correlated register and instance state for both outcomes across
  submissions, coalescing identical paths. More than eight distinct paths
  or exhausting the per-submission fork budget of 1,048,576 entries stops
  capture with `capture_predication_limit`. An empty unresolved
  list covers only the ranges the recorder recognizes.
  Arbitrary shader pointers and unknown descriptor layouts require further work.
  A missing observation is never synthesized. Unsupported commands can require
  another capture once their dependencies are understood.
* Replay processes submissions serially. Completed linear pixel writes, indexed
  compute outputs, scratch and release labels can supply later reads. A newer
  intersecting observation invalidates that cached range. Cross-queue concurrency,
  arbitrary DMA, partial alias reconstruction and general tiled writeback are
  unsupported. Synchronization-only replay checks the scoped packet shapes,
  scratch ownership, wait values and clock consumption. It does not signal a
  host interrupt or present a blank surface.
* Indexed geometry can load D32 or packed D32/S8 from a previous pass.
  Uniform planes use a clear. If either plane varies, a preceding render
  encoder restores the decoded pixels from shared buffers on the same
  Metal command buffer. The draw then loads both applicable attachments.
  Every depth sample must be finite and in [0, 1]. Guest writeback still
  uses the validated tile layout, write masks and independent HTILE checks.
  Restoring a depth attachment does not publish a display frame.
* Live draw replay requires a supported observed batch or ordered frame with
  validated artifacts. The generated-only mixed and pixel fixture paths retain
  their origin checks. Large sidecars are available for analysis and range
  resolution, including indexed compute buffers larger than 4 MiB. Paths that
  require a self-contained v1 record still enforce its size and resource-count
  limits.
* For a registered observed batch, replay matches the port, slot, attachment
  geometry, producer versions and last writer before reading the selected
  target. A fill or sample alone cannot establish that a draw produced it.
  The supported tiled RGBA8 and BGRA8 VideoOut layouts export RGBA PNGs.
  Channel conversion only affects the readback. Linear
  registrations remain available for analysis. An unmatched display or
  unsupported batch fails before image export.
* Existing ordered captures require their original `registration.json` and
  `export/frame.json`, plus any associated backing files, `pack/pack.json`
  and storage proof required by the existing validation path. Keep the directory
  layout intact. The new capture hook does not compile arbitrary guest shaders.

## Verification

Run `ctest --test-dir build -R 'gpu.offline|gpu.rdna|runtime.scoped_resources' --output-on-failure`.
Generated inputs exercise cross-queue label reuse, clock and queue gaps, damaged
sidecars, valid file substitution, strict failure, shader diagnostics and PNG
equality with the legacy renderer. The `gpu.rdna.replay` test checks a 5 MiB
compute output consumed on a second queue, including unchanged padding. The
`gpu.rdna.pixel` test samples a prior Metal render target, checks newer CPU
observations take precedence and rejects a missing producer.

Local Animal Well sequences 1, 21, 963, 965 and 1621 each matched the corresponding
3840 × 2160 reference over all 33,177,600 decoded RGBA bytes. Independent
pixel counts and checksums matched for all five. Only sequence 963 had nonzero
RGB, with 58,182 non-black pixels. A generated registered-target fixture checks
both RGBA and BGRA byte order and rejects an unrendered slot, wrong handle,
overlapping addresses and unsupported formats.

A generated stream binds a program and grid on the first submission. The
second updates only part of the descriptors and fills the other display
buffer from the first submission's output. Tests compare all 131,072 output
bytes by CRC32 and check the converted BGRA readback. They also cover
a blank followed by slot reuse, a wrong blank handle, a changed registration,
a repeated slot, writes to a held buffer, writes after a flip and attempts
to inherit another queue's registers.

An isolated integration build with the scoped runtime's AudioOut and mapping
changes restored a compatible 89-million-call Pathless checkpoint. Offline
replay consumed 16 submissions across two queues, eight suspensions and 32
timestamp samples. Five submissions carried a 3840 × 2160 tiled BGRA8
registration. All 50 label writes matched independent address, byte count and
CRC32 checks against the command packets and timestamps. The guest reached
`unsupported_uds_context` at the same import as the independent runtime run.
There was one blank flip and no draw. This verifies registration capture and
synchronization only. Reaching that boundary depends on the services in the
capture build.

An isolated integration based on the parallel scoped runtime's mixed graphics
implementation (rebased as `e388547`) restored the 89-million-call checkpoint.
The build included the stream hook, a read-only post-commit checksum check,
and local CPU and math extensions for later guest execution. These runtime
changes are outside this PR. The recorder alone cannot retire new GPU work.
A pending submission without time samples failed strict replay with
`missing_release_timestamp`. A separate mid-queue probe without the initial
graphics history failed with `unproven_depth_shader_state`.

Static analysis recognized all 13 dispatches without Metal execution. Strict
replay of the continuous capture completed 17 submissions. The last one
contained 23 barriers and two predicated indirect buffers. The first performed
depth maintenance and the second predicate was false. All 80 output records
matched independent label checks and isolated kernel probes. After live
retirement, the guest CRC32 values matched replay for 18 written ranges and
the original observations for 53 untouched ranges. The registered 3840 × 2160
slot 0 PNG matched its zero backing byte for byte. The next stop was an
unresolved resolver import before another submission. No non-black Pathless
frame has been verified.

A second experiment stopped after 93,049,000 service calls with 16 submissions
retired. Two compatible integration builds restored that same private checkpoint
in 515 ms and 699 ms as reported by the runtime, excluding qualification.
Recording through submission 17 produced just one submission at graphics
serial 18. Both recordings had byte-identical PS5S and range files. All
six indirect register tables were readable. Of 30 ordered writes, 26 matched
exactly and four matched the respective recorded clocks. A read-only comparison
again verified all 71 ranges against live memory. The image matched the
continuous recording. Service counts at retirement differed between runs,
and a separate run from an earlier checkpoint used different allocation
addresses. These checks establish replay equivalence for each recording,
without establishing identical live scheduling across checkpoint restores.

See the [shader matrix and Metal integration contract](shader-matrix.md) for checkpoint comparisons.

See [Metal graphics diagnostics](graphics-archive.md#metal-replay-diagnostic) for the optional generated PS5S draw path.

### Shader readback regressions

With the [archive Metal bridge](../tools/anyps5/metal/execution.md) configured,
set `PS5_ARCHIVE_SPIRV=ON` and supply `SPIRV_AS` or put spirv-as on PATH.
CTest assembles the generated vertex ballot fixture and runs it through
gpu_replay. The test checks 65,536 lane results on each dispatch. Timings
are informational and have no performance threshold.

Two optional CMake paths enable private replay cases. Use only trusted
captures and validated modules. Keep these directories and all readbacks
outside Git. The gameplay test also works without the archive bridge.

```sh
cmake -S . -B build -DBUILD_TESTING=ON \
  -DPS5_GAMEPLAY_CAPTURES="$PRIVATE/gameplay" \
  -DPS5_ARCHIVE_CASES="$PRIVATE/modules"
cmake --build build --target gpu_replay gpu_observed_metal
ctest --test-dir build -R 'gpu.offline.gameplay|gpu.archive.(ballot|readback)|gpu.observed.ordered_frame' -V
```

* **Gameplay** uses the Animal Well sequences 1894 through 1897 identified
  in [the baseline](../tests/gpu/gameplay_replay.json). Each numbered
  directory needs frame.ps5s, registration.json, the sampled and tiled
  backings, export and pack. Include the receipt and six tile files from
  1898 for the last comparison. If present, directory 963 also runs the
  intro check with its storage proof. To retain all gameplay outputs, run
  `python3 tests/gpu/gameplay_replay.py build/experiments/gpu/gpu_observed_metal "$PRIVATE/gameplay" "$PRIVATE/new-output"`.
  The output directory must be new.
* **Archive** uses three Pathless invocation modules with matching .push
  files. Supply primitive-1714219.spv and the logical result of checked
  [physical lowering](../tools/anyps5/metal/physical-reads.md) for
  primitive-3989078.spv, both generated with subgroup64. Include
  pixel-3152466.spv and its generated zero-varying triangle vertex module
  zero.spv. The test creates the other bindings and checks all 64 vertex
  records, then both color and depth planes at quad bases 0 and 60.
  This is a representative subset of the archive.

The gameplay test runs 105 ordered draws with 31 distinct fragment modules
per submission. It compares six tiled results byte for byte against the
next live submission's initial attachments, including padding. These cover
RGBA8, RG16Float and RGBA16Float. Sample-only inputs have no writeback.
For each draw-written resource the log identifies its last fragment module,
format, surface version and output digest. Earlier writers may contribute
through blending. The 24-resource fingerprint hashes the ascending sequence
of little-endian 64-bit addresses followed individually by the SHA-256 of
each payload. This fingerprint and the full RGBA hashes freeze M3 Pro
replay results. Only the next-frame tile comparisons have independent live
byte references. The tests use existing shader packs and require no CPU
runtime or presentation.

### Isolated indexed replay

Use a private, single-submission graphics journal with all required resource
ranges. Generate shader pairs with trusted local tools and a new output directory.
Supply the expected pack SHA-256 and the number of draws. For a frame with
no extra resources use the frame SHA-256 and the following commands.

```sh
python3 -B tools/anyps5/indexed_pack.py "$journal/1/frame.ps5s" "$pack" \
  --sha256 "$expected" --count "$draws" --first-draw "$compiler" \
  --spirv-val "$validator" --translate-stage "$translator"
build/experiments/gpu/gpu_replay "$journal" --probe-indexed-initial "$pack"
```

The tool paths must be absolute. The pack contains executable Metal source.
Only supply host-generated packs you trust. Each pair's manifest detects mixed
or stale files. For additional resources add `--ranges "$journal/1/ranges.bin"`
to the pack command and use the [framed digest](../tools/anyps5/README.md#indexed-queue-export).
The journal checksum and allocation layout are checked independently.

The indexed probe follows bounded physical command segments. A tiled clear
and repeated draws on one attachment may span segments. A global acquire
makes pending writes available to shaders. Adjacent passes on the same
color and metadata planes may temporarily disable stencil testing. The
next attachment load retains the previous version while shader reads
still exclude pending stencil writes. For a display chain, the registered slot, dimensions,
CMASK and guarded call must all be supported. An inactive guarded call requires
a captured zero predicate with no conflicting writes. A planning-only report
has `executed=false` and returns a nonzero exit status.

This diagnostic uses initial queue defaults for missing optional registers.
A late capture can inherit different values. Replay returns changed pixel
counts, RGB diversity capped at 256 per rendered pass and checksums of staged guest
writes. It never commits guest memory, retires queue labels or presents a
frame. A uniform clear may change every pixel. Confirm queue history and
presentation independently before interpreting these results as display output.
