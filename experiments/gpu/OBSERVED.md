# Offscreen replay of registered shader programs

Full live replay remains blocked on a genuine graphics submission.
The saved observations stop at command construction. They contain no
evidence of submission, completion, presentation or the final game image.
The queue and submission fields used to package prefixes for local checks
were generated. Do not classify these files as live captures.

## Evidence from the three draw boundaries

The longest prefix contains 12 direct compute dispatches before the first
automatic draw. They write 11 disjoint destinations. One is written twice.
Each dispatch writes 24,576 uint4 records in groups of 64 lanes. Both the
kernel and the destination descriptors are validated before use.

| Draw | Active vertex records | Captured bytes | Pixel program | Texture | Blending |
| --- | --- | --- | --- | --- | --- |
| 1 | 0–5 | 192 | UV modulation | Cleared RGBA8 | Source alpha for RGB, maximum alpha |
| 2 | 0–23 | 768 | Masked color | Unbound | Source alpha for RGB, maximum alpha |
| 3 | 24–35 | 384 | Masked color | Unbound | Disabled |

All three draws select the same 113-word primitive entry. It reads an
indirect selector pair, fetches two typed attributes, converts XY to clip
space and divides UV by integer texture dimensions. The host packs only
the 20 active bytes of each 32-byte record after resolving the first vertex.
Applying the first vertex again in Metal would shift the third draw twice.

The first fragment uses scalar buffer loads, interpolation, reciprocal,
sine, bounded horizontal displacement, an image sample and packed exports.
The other fragment compares sampled RGB, updates the execution mask and
has two exits. Reading only through its first end instruction would drop
the empty-mask path. The exact entry lengths are 40 and 43 words.

All three targets and the first sampled image match prior uniform fills.
Each is a 320×180 RGBA8 surface occupying six 64 KiB blocks. A repeated
packed pixel is invariant under swizzling. The renderer checks the full
393,216-byte allocation before initializing a native texture. It never
reinterprets arbitrary tiled bytes as linear rows. See the
[AMD GFX10 address library](https://github.com/GPUOpen-Drivers/pal/blob/dev/src/core/imported/addrlib/src/gfx10/gfx10addrlib.cpp).

Draws 2 and 3 explicitly set all eight texture descriptor words to zero.
That resource returns transparent black under the
[AMD RDNA 2 instruction set, page 73](https://www.amd.com/content/dam/amd/en/documents/radeon-tech-docs/instruction-set-architectures/rdna2-shader-instruction-set-architecture.pdf#page=73).
The implementation binds one constant texel after validating the sampler.
A missing descriptor word is an error.

### Modulation limits

The renderer bounds the phase before converting radians to turns.
For texture coordinates, it takes the largest absolute V across the
active vertices after division by the texture height constant. For
color-derived coordinates it uses the full UNORM range. The sum of
absolute frequency times that bound and absolute phase must stay within
256 turns. For example, a frequency of 2,000 with V between 0 and 0.25
and zero phase reaches only 500 radians. The same frequency at V = 1
exceeds the supported range. Both checks precede Metal encoding.

## Input still needed from the producer

Capture the following bytes at the same observation boundary as the
commands, register tables, shader allocations and active vertex records.
Do not reconstruct them from the target dimensions or a later frame.

| Input | Binding | Required evidence |
| --- | --- | --- |
| Fetch selectors | SH 0x2c96–97 | Two dwords at the referenced address |
| Viewport divisors | SH 0x2c8c–8f | Two floats at byte offset zero |
| Texture divisors | SH 0x2c90–93 | Two signed integers at byte offset zero |
| Amplitude and frequency | SH 0x2c1c–1f | Two floats at byte offset zero |
| Phase | SH 0x2c18–1b | One float at byte offset 0x570 |
| Window offset | CX 0xa080 | Explicit state for a window-relative scissor |

The prefixes contain the descriptors but omit these pointed-to bytes.
The raster path cannot infer a zero window offset from an absent write.
The renderer requires explicit full target and shader masks for MRT0.
Partial masks, descriptor overrides, nonuniform tiled uploads, compressed
surfaces, extra mip levels and dispatches after draws remain unsupported.
These restrictions describe the current implementation. A live submission
is needed to determine which additional cases the producer actually uses.

### Identify the required ranges locally

Run `gpu_draw_audit --submission capture.ps5s --requirements` to list
the exact shader reads for up to 64 draws. This opt-in mode prints guest
addresses. Keep its output private. The default audit omits addresses.
Each draw refers to zero-based range IDs. Identical reads share an ID
within the submission. Adjacent reads and reads of different widths stay
separate. The phase range starts at the selected dword, after adding 0x570.

`captured=true` means one resource snapshot contains the whole interval.
Use the default audit to check its values. `missing_window_offset=true`
requests CX 0xa080 at that draw. A false flag can also mean the scissor
ignores the offset. The report covers only the inputs listed above.
It does not establish ownership or readiness. Verify both before staging
any bytes at the original boundary. Regenerate the report for each capture.

## Reproduce the independent checks

Use a Release build on Apple Silicon with testing enabled. The following
commands write only generated inputs and the final tightly packed RGBA8
texture. Keep any separate private captures outside Git and CI artifacts.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF
cmake --build build --parallel 8
ctest --test-dir build --output-on-failure
tools=build/experiments/gpu
"$tools/gpu_observed_test" --fixture > build/control.ps5s
"$tools/gpu_draw_audit" --submission build/control.ps5s
"$tools/gpu_fill_metal" --submission build/control.ps5s
"$tools/gpu_observed_metal" --submission build/control.ps5s > build/control.rgba
```

The audit reports each dependency independently. Check the summary for
`status=incomplete` even when the process exits successfully. The audit
never executes the work. The fill probe executes only initial dispatches.
The renderer validates the complete batch before publishing any pixels.

The generated control uses four fills followed by three draws. Two draws
sample a preceding render target. The last target starts blue, so skipping
the last draw cannot pass the red or transparent-black comparison.
The renderer uses one command buffer and one completion wait, followed by
one readback. Tracked resources preserve order across encoder boundaries.
Only self-contained scratch synchronization is supported. The reducer
checks the label sequences and the adapter requires a fresh global acquire
before each draw. No label or fence is published back to a guest queue.

## Results and timing boundaries

The isolated compute comparison verified 4,325,376 bytes per pass across
all 11 destinations. The registered shader entries from the private
observations also ran together on generated resources. All 230,400 bytes
matched the independent control. This establishes shader compatibility
under controlled inputs. It does not establish the original draw colors.

The generated three-draw test times one cold renderer call and 20 warm
calls through readback. It excludes PS5S parsing, plan construction and
the CPU pixel comparison. On one Apple Silicon run, cold time was 59.5 ms,
warm median was 0.61 ms and warm p95 was 1.47 ms. The process reused two
translated shader pairs, three render pipelines and four native textures.
Cold measurements include device compilation and may vary with driver
caches. These measurements do not predict the frame rate of a game.
