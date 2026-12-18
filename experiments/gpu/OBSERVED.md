# Offscreen replay of registered shader programs

The local diagnostic on #334 reached **19 automatic triangle draws and
19 compute fills** during command construction. The default audit remains incomplete.
Both texture dimension integers were zero at every draw. Every relative
scissor lacked an explicit CX window offset. Obtain valid divisors and
window state at the same boundary as the commands. Never substitute the
target size, assume a zero offset or borrow values from a later frame.

No genuine guest graphics submission was observed. Local prefix checks
used generated queue and sequence fields. Keep those files classified as
diagnostics. They establish no guest completion, presentation or game image.

## Observed command order

The fills wrote 16 distinct destinations. The initial 12 fills covered
11 destinations, including one overwrite. Each initial dispatch wrote
24,576 uint4 records in groups of 64 lanes. Additional fills occurred
between draws. A final uniform clear wrote an unrelated allocation.

| Draw | Active work |
| --- | --- |
| 1 | Records 0–5, 192 bytes. UV modulation samples a cleared RGBA8 image. RGB uses source alpha and alpha uses maximum. |
| 2 | Records 0–23, 768 bytes. Masked color with an unbound texture and the same blend state. |
| 3 | Records 24–35, 384 bytes. Masked color with an unbound texture and blending disabled. |
| 4 | Three alpha samples with a shared sampler. The GBA write mask preserves destination red. |
| 5–6 | Horizontal and vertical seven-sample filters. Draw 6 writes back to draw 4’s attachment. |
| 7–17 | Eleven slices of 144 records on a 1280×720 target. First vertices advance from 1104 to 2544 in steps of 144. |
| 18 | A 402-word procedural fragment program adds to a 320×180 target. |
| 19 | A 254-word alpha-gated color program adds to the same target. |

The first three draws share a 113-word primitive entry. The host applies
the first vertex once and packs the active 20 bytes of each 32-byte record.
The 40-word modulation program displaces U before sampling. The 43-word
masked program compares RGB and has a second exit for an empty execution
mask. Preserve both exits when extracting the entry.

The first three targets and first sampled image each occupy six 64 KiB
blocks. A uniform packed pixel survives swizzling. The renderer checks
the full 393,216-byte allocation before initializing a 320×180 texture.
Arbitrary tiled uploads remain unsupported. See the
[AMD GFX10 address library](https://github.com/GPUOpen-Drivers/pal/blob/dev/src/core/imported/addrlib/src/gfx10/gfx10addrlib.cpp).

Draws 2 and 3 explicitly set all eight texture descriptor words to zero.
After checking the sampler, replay binds one transparent black texel per
the [AMD RDNA 2 instruction set, page 73](https://www.amd.com/content/dam/amd/en/documents/radeon-tech-docs/instruction-set-architectures/rdna2-shader-instruction-set-architecture.pdf#page=73).
A missing descriptor word is an error.

## Capture and audit

In a CPU-enabled build, adding `--capture-submission NEW_FILE` to a
`ps5_live` execution mode requests a separate diagnostic file. The writer
requires a new path. With `graphics_submission=not_reached` there is no
submission file. When a snapshot exists, check `capture_file` and
`draw_input_capture` independently.

The [paused capture path](../../src/runtime/agc_draw_inputs.hpp) in #346 resolves
the registered shader pair before reading active scalar intervals. It
checks allocation ownership, GPU visibility, aliases and consistency
with existing snapshots. The whole command buffer allocation is excluded.
Successful staging enriches only the file copy. If staging is unavailable,
the writer falls back to the original snapshot. Check `draw_input_reason`
when present. Execution and observers always use the original snapshot.

The last paused diagnostic identified seven distinct intervals across
19 draws. Each active shader pair and the applicable selectors, viewport,
filter spacing, parameter pair, phase and RGBA values passed their
individual checks. The zero texture divisors still fail value validation.

| Input | Binding | Active read |
| --- | --- | --- |
| Fetch selectors | SH 0x2c96–97 | Two dwords |
| Viewport divisors | SH 0x2c8c–8f | Two floats |
| Texture divisors | SH 0x2c90–93 | Two positive signed integers |
| Modulation, procedural or color parameters | SH 0x2c1c–1f | Two floats |
| Phase | SH 0x2c18–1b | One float at byte offset 0x570 |
| Filter spacing | SH 0x2c18–1b | One float at byte offset 0x584 |
| Color | SH 0x2c18–1b | Four floats at byte offset 0x4e0 |

Run `gpu_draw_audit --submission FILE` to inspect values, active bindings,
ordering and surface versions without GPU execution. It omits addresses.
Check the summary even on exit code zero. An incomplete report can identify
both `invalid_primitive_dimensions` and `unknown_window_offset` on one draw.

Append `--requirements` to list exact reads for up to 64 draws. **Keep
this output private** because it prints guest addresses. Draw numbers
start at one. Range IDs start at zero and are local to one observation.
Only identical intervals share an ID. `captured=true` means one snapshot
covers the whole interval. `missing_window_offset=true` requests CX 0xa080
for a relative scissor. A scissor that ignores the offset leaves the flag
clear. Regenerate the report for each capture.

The modulation check bounds absolute frequency times the largest absolute
normalized V plus absolute phase to 256 turns. With zero phase and a
frequency of 2,000, V up to 0.25 gives at most 500 radians. V of 1 exceeds
the supported range.

## Export one verified offline target

Build `gpu_draw_audit` and `gpu_observed_metal` as below. With an authorized,
self-contained PS5S v1 submission and a new output path outside the checkout, run

```sh
python3 tools/export_frame.py --bin-dir build/experiments/gpu "$run/first.ps5s" "$run/first.png"
```

The command audits a private copy and requires a checked dependency report.
An incomplete audit stops export even if the audit process exits successfully.
The renderer verifies two passes, including the dimensions of the last draw’s
target. The PNG preserves raw RGBA8 channels and Metal row order, starting
at the top left. Publication requires a filesystem supporting hard links.
Existing destinations are preserved. To investigate a failure, run the
individual probes below locally with the same submission.

A generated tag yields `evidence=generated_control`. A live tag yields only
`evidence=offline_replay`. Both report `presented=false`. To attribute a
submission to a game, retain independent same-session records linking the
snapshot digest to the guest submit, queue and sequence. Window presentation
additionally requires matching buffer generation, GPU completion, flip and
presentation records. Keep captures, images and identifying records private.

## Reproduce the generated checks

Run from the repository root on Apple Silicon. The fixture below uses
four fills and three draws. Its last two draws sample prior targets.
The mixed tests cover all 18 earlier prefixes and the optional nineteenth
draw, including warm cache reuse and recovery after an invalid final draw.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF -DBUILD_TESTING=ON
cmake --build build --parallel 6 --target gpu_observed_test gpu_draw_audit \
    gpu_draw_profiles_fixture gpu_fill_metal gpu_observed_metal \
    gpu_mixed_sequence_metal_test gpu_mixed_color_test
ctest --test-dir build --output-on-failure \
    -R '^gpu\.(draw\.(audit|profiles)|observed\.(batch|replay|export)|metal\.(mixed_sequence|mixed_color))$'
tools=build/experiments/gpu
"$tools/gpu_observed_test" --fixture > build/control.ps5s
"$tools/gpu_draw_audit" --submission build/control.ps5s
"$tools/gpu_draw_audit" --submission build/control.ps5s --requirements > build/control.ranges
"$tools/gpu_fill_metal" --submission build/control.ps5s
"$tools/gpu_observed_metal" --submission build/control.ps5s --verify > build/control.rgba
wc -c < build/control.rgba
```

Expect `status=checked` for the generated control. The fill probe checks
only the initial dispatches. The full adapter tracks later overwrites and
requires a fresh global acquire before each draw. It checks scratch label
sequences locally and publishes no guest labels or fences.

`gpu_observed_metal --verify` rebuilds the batch from the same immutable
snapshot and repeats the render on a warm renderer. It compares both
readbacks before writing one tightly packed RGBA8 image to stdout.
Expect 230,400 bytes on stdout. The stderr summary includes
`passes=2 verified=true` and `presented=false`. Omitting `--verify` selects
a single pass. The [native executor](CONTINUOUS.md) delivers a Metal
texture without CPU readback. Its verification consumer can explicitly read pixels.

The opt-in first-draw control uses one immutable capture and stops after the
earliest draw. Run `gpu_observed_metal --submission FILE --first-draw --verify`
to require complete scalar/vertex/target provenance, prior-fill versions and
valid renderer arithmetic. It performs two synchronous offscreen passes with
Metal's boolean visibility result and reports `first_draw_only=true`,
`coverage=true|false`, target/sample writer versions and packet offsets, and
`presented=false`. It never fabricates zero dimensions or images; raw owned
snapshots may still be retained by a diagnostic capture, but an arithmetic
failure is reported as `invalid_primitive_dimensions` before rendering.

On rejection, inspect `reason`, `stage` and the available shader or packet
word offset. `draw_index_zero_based=1` identifies draw 2. A dispatch with
`prior_draws=3` follows three draws. `range_bytes` gives the affected
length when available. Queue, sequence and origin describe the decoded
file. A source tag alone cannot establish live execution.

Earlier isolated compute checks verified 4,325,376 bytes per pass across
the 11 initial destinations. The original three-draw shader control also
matched all 230,400 output bytes on generated resources. Those comparisons
establish compatibility under the controlled inputs only.

An earlier three-draw run timed the renderer through readback, excluding
PS5S parsing, batch construction and CPU comparison. Its cold call took
59.5 ms. Across 20 warm calls the median was 0.61 ms and p95 was 1.47 ms.
It reused two translated shader pairs, three render pipelines and four
native textures. Driver caches can affect the cold measurement. See the
[continuous run](CONTINUOUS.md) for separate native texture timings.
