# Offline C1 probe

After the root build, run `ctest --test-dir build -R gpu.miniatures` for
original in-memory examples. To opt into the public C1 data, run
`cmake --build build --target gpu_capture`. This fetches the pinned
[submission and run](https://github.com/mihawk-99/PS5_Vulkan/tree/3a6f00df0c1cc35c6514290b6c4949769fce0b6a/golden/c1-triangle),
repository README and license once. It checks each SHA-256 on every run
and writes the source, revision, digests and declared repository license
(GPL-3.0-or-later) to `build/experiments/gpu/cache/provenance.json`.
Keep this local cache out of releases and CI artifacts.

Python matches the run and converts explicitly captured chunks to a sparse
map of 64-bit byte addresses to 32-bit values. The C++ probe reads decimal
tokens on stdin (word and mapping counts, command words, address/value
pairs, two shader words) and emits JSON. It checks the complete stream
before consulting any snapshot. Packet offsets count words from zero.

## Results and independent comparisons

* All 104 words form 18 Type-3 packets. Draws at 58 and 85 have counts 6
  and 3. Releases start at 88 and 96. The packet at 37 references three
  pairs at 0x200076000, in C1 stage 0 at +0x6000. The second lookup at
  66 finds matching values in stage 1. Removing the first 24 bytes gives
  `missing_range` at 37. Dropping the final word gives `truncated_packet`
  at 96, even with the first table absent.
* [Linux v6.12 packet definitions](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/amdgpu/soc15d.h)
  identify opcodes 0x2d, 0x49 and 0x76. The latter uses shader register
  base 0x2c00. Offset 0x8c gives 0x2c8c, independently matching
  [GC 10.3 SPI_SHADER_USER_DATA_GS_0](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/include/asic_reg/gc/gc_10_3_0_offset.h)
  at 0x1a2c plus [segment base 0x1260](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/amd/include/sienna_cichlid_ip_offset.h).
  Packets 47 and 76 change its first value from 0x30100 to zero.
* A separate shader check follows the candidate stage 1 pointer at +0x2010
  to 0x200083000. Its address agrees with the shifted value at +0x2064.
  [AMD's machine-readable RDNA 2 ISA](https://gpuopen.com/machine-readable-isa/)
  (amdgpu_isa_rdna2.xml dated 2026-02-20, MIT, SHA-256
  `d671ecbc36543674ab59e9b2feffd56718fd2137e7ad913c314f2e2508b9f4f7`)
  identifies VOP1_INST_LITERAL opcode 1 as V_MOV_B32. With source 255,
  bits 17–24 select v0 and the following word supplies 0x3f70f0f1.
  This checks one candidate instruction encoding in isolation.

The default inspector expands CX (0x9f), SH (0x63) and UC (0x64) pairs
from checked snapshots. The pinned C1 run only supplies UC table bytes.
Its probe leaves CX and SH packets opaque and checks their framing.
PS5 register meanings, descriptor formats, lane masks, program selection
and fence effects still need independent observations.
Vary one binding or shader constant per capture and compare the command
changes and pixel readback before attributing rendered output to these
writes. The probe never executes the captured shader.

## Synthetic fragment test

Run `ctest --test-dir build -R 'gpu[.]' -V`. The miniature tests validate
the shader result and failure offsets without Metal. The offscreen test
requires a Metal device and reports a skip if none is available.

The original fixture supplies exactly one two-word instruction.
`0x7e0002ff` moves the following 32 bits into v0. Our test convention
interprets v0 as a finite float in [0, 1] and binds it to fragment buffer
0. A fixed Metal shader scales sampled RGB before source-over blending
and preserves sampled alpha. This convention is specific to the fixture.

Only the literal changes between draws. With `0x3f800000` (1.0), the
top-left texel blends to (120, 40, 60, 255). With `0x3f000000` (0.5),
it blends to (65, 30, 45, 255). The test checks all three visible texels
within one level per channel, exact clear and exterior pixels, and the
completion signal. It excludes the shared diagonal from frame comparison.
Shader errors use zero-based word offsets within the shader, so a trailing
instruction fails at word 2. Full programs and live submissions remain open.

## Synthetic shader pair and queue

Run `ctest --test-dir build -R 'gpu[.]synthetic' -V` with either CPU setting.
The pair and queue tests run without a GPU. Resource checks require Metal,
and the multiframe guest also requires CPU support. The encodings below belong to the generated
fixtures. They provide no evidence of console shader or queue semantics.

* `gpu.synthetic.pair` checks the translated vertex data and gain before
  rasterization. Each vertex word contains four bytes from high to low
  (EMIT opcode 1, XY mask 3, U, V). Each UV component is zero or one.
  Three exports become Metal vertex buffer 0 with clip coordinates
  (2U − 1, 1 − 2V) and the original UVs. The fragment stage appends
  `0x020f0100` to the original literal move. This selects SAMPLE opcode 2,
  RGBA mask 15, perspective interpolation 1 and texture slot 0. Opcodes
  3 and 4 swap red with blue and invert RGB, respectively. Both operate
  before gain and leave alpha unchanged. Errors
  count words from zero within the offending stage.
* `gpu.synthetic.queue` submits successive frames to one synchronous queue.
  One frame can be outstanding. The queue owns the translated data and
  16 texture bytes. Its texture version changes when the address or bytes
  differ from the previous accepted binding. Fences must increase even
  after discard. Completion, flip and confirmed presentation have separate
  records. Headless retirement preserves the previous presentation record.

The synthetic register block may span several writes before the single
draw. The final values of all five registers must be present. A missing
texture points to the last address write. Unsupported flags, formats and
packet sequences stop at their packet header. Fence mismatches point to
the release value. C1 inspection remains independent.

## Generated guest frames

With the default Release test build and Unicorn installed, run from the repository root.

```sh
ctest --test-dir build -R 'runtime[.]draw|gpu[.]frames' -V
build/experiments/gpu/gpu_frames build/draw --present
```

The demo compares each complete fixture in `build/draw` with the corresponding
embedded build output before creating its engine. The runtime test applies
command and fence mutations only to a verified in-memory copy. Each
session retains its queue across draw calls, including the last accepted
fence and texture version. A test loops A back to its entry after the flip.
Repeating fence 7 fails at release word 11 before the second renderer call.
A separate session accepts fence 7 followed by 8.
A failed draw cancels the session. The first test uses a recording
renderer and needs no GPU. The second uses Metal without opening a window.
The optional window shows the two verified readbacks in flip order. Each
`presented` line requires both command completion and a drawable callback with
a positive presentation time within five seconds. The window processes events
while waiting. A late callback cannot advance the frame count. Exit 77 indicates
unavailable hardware or display.

[draw.S](../../tools/fixtures/draw.S) builds two raw x86-64 variants. A adds
40 and 2. B reads its TLS word and adds the value through a pointer at a
different load address. Each checks its result before an INT3 submit. The
fixture ABI uses RDI for 18 command words, RAX for six shader words (fragment then
vertex, three each) and R11 for 16 texture bytes. The session snapshots all
three ranges before decoding.
A successful synchronous draw returns its completed fence in R11. The guest
checks that value, then requests a flip with the fence in RDI.

| Guest | Gain | First texel RGB | Expected top-left RGB | Fence |
| --- | --- | --- | --- | --- |
| A | 1 | 220, 40, 60 | 120, 40, 60 | 7 |
| B | 0.5 | 100, 200, 60 | 35, 70, 45 | 8 |

The offscreen pixel tolerances above apply to both guests. Command offsets
count words from the submission start. Shader offsets count from the start
of each stage. This single-thread fixture protocol exercises the existing synthetic
decoder. The [backend comparison](compare/README.md) checks identical decoded
workloads on direct Metal and MoltenVK. Console graphics APIs and live game
frames remain separate work.


## Multiple frames in one synthetic session

```sh
ctest --test-dir build -R 'gpu[.]synthetic[.](resources|multiframe)|runtime[.]draw' -V
build/experiments/gpu/gpu_multiframe build/draw --present
```

Generated guest M advances through three command and shader records in one
Unicorn context. It checks the returned fence before requesting each flip.
The normal run reads an immutable fixture. Negative tests change the second
record in memory to verify that a missing texture or unsupported opcode
cancels the session before another renderer callback.

| Fence | Texture | Sample operation | Top-left RGB | Cumulative uploads |
| --- | --- | --- | --- | --- |
| 7 | First | Identity | 120, 40, 60 | 1 |
| 8 | First | Swap red and blue | 40, 40, 140 | 1 |
| 9 | Second | Invert RGB | 88, 48, 128 | 2 |

The session uses one Metal device, command queue, shader library, input
texture and render target. Draws finish synchronously before reuse.
The fixed shader takes the operation and gain as parameters. Only blending
changes pipeline state, so at most two pipelines are retained. The three
frames above share one. The renderer uploads the 16-byte texture again
when its guest address or contents change. Destroying the renderer releases
the cached resources.

The CPU-independent resource test changes bytes at the same address, rebinds
identical bytes at another address, toggles blending and checks both pixel
values and cache counts. Headless runs check completion and flip separately.
Only the optional window confirms drawable presentation. All inputs are
synthetic and provide no live-game frame evidence.

## Graphics submission bridge

Record the first generated submission and check the same bytes without a
guest or window. The diagnostic command skips Metal initialization.

```sh
mkdir -p captures
run=$(mktemp -d captures/submission.XXXXXX)
build/experiments/gpu/gpu_record build/draw A "$run/a.ps5s" --submission > "$run/guest.rgba"
build/experiments/gpu/gpu_replay "$run/a.ps5s" --diagnose
build/experiments/gpu/gpu_replay "$run/a.ps5s" > "$run/offline.rgba"
cmp "$run/guest.rgba" "$run/offline.rgba"
```

The runtime checks all ranges and copies guest memory before decoding.
With recording enabled, `Session::last_submission()` retains a complete copy
even when the decoder rejects it. A failed read leaves no partial snapshot.
PS5S contains one submission, so replay cannot establish prior queue state,
completion, flip or presentation. Use PS5G for generated frame histories.
Generated draws and PS5G replay allow a texture to overlap command or shader
memory when the shared bytes match. PS5S v1 requires disjoint ranges even
when overlapping bytes match.

The bounded startup owner can register a `GraphicsSite` after verifying its
import binding, trap, CALL continuation and argument layout. At the matching
service, the runtime snapshots the explicit ranges and stops after the first
decode attempt. It never acknowledges a fence or resumes the guest there.
The current live path initializes the user service and stops before
`scePadInit`. It has no verified submission site. Adding `--capture-submission NEW_FILE` to an execution mode
therefore reports `graphics_submission=not_reached` and creates no file.
Once a site is registered, a complete observation can be saved even on
decode failure. Keep these files private. The writer refuses existing paths.

Both formats support `--diagnose`. The JSON reports offline replay, recorded
source, queue, one-based sequence and submit PC. Decode order is packet,
vertex, then fragment. On failure, inspect the stage, zero-based word offset,
raw operation and guest word address, plus the Type 3 opcode or missing
resource range when available. File source tags are claims. A file marked
live cannot establish live execution or earn presentation credit.

### PS5S version 1

All integers are little endian. The 32-byte header contains ASCII `PS5S`,
32-bit version, origin (1 generated, 2 live), queue ID and sequence,
64-bit submit PC and 32-bit resource count. Commands, vertex, fragment
and resources follow in order. Each has a 64-bit guest address, a 32-bit
count and inline data. Counts measure 32-bit words for commands and shaders,
bytes for resources. Absent shader stages have zero address and count.
A trailing CRC32 covers all preceding bytes. Disjoint ranges, aligned word
buffers, at most 65,536 words per buffer, 256 resources and 4 MiB total
bound the copy. The decoder supports the existing test protocol only.

## Generated submission capture and offline replay

Use a Release test build with Unicorn to record A, B or M. The replay
executable only needs Metal and a capture. The example uses a second
build configured with `-DPS5_CPU=OFF` to verify that separation.

```sh
mkdir -p captures
run=$(mktemp -d captures/generated.XXXXXX)
build/experiments/gpu/gpu_record build/draw M "$run/m.ps5g" > "$run/original.rgba"
build-static/experiments/gpu/gpu_replay "$run/m.ps5g" > "$run/replay.rgba"
cmp "$run/original.rgba" "$run/replay.rgba"
```

In the [macOS app](../../docs/user_interface/README.md#replay-a-capture), choose **Open Capture…**
and select `m.ps5g` to navigate the same frames and inspect the recorded
events. The UI renders directly from the validated capture.

Each output contains one 32×32 RGBA8 image per draw in submission order,
4,096 bytes per image. The recorder creates a new capture only after all
generated draws retire. It refuses to replace an existing file. The
capture contains inputs and synchronization records only. Replay uses a
fresh queue, decodes the packets and shader pair again, and renders from
the captured texture bytes without opening the guest fixture or a window.

### Reusable interfaces

Call `Session::start_capture(queue_id)` once before the first dispatch.
The session owns a bounded capture of one queue. Each successful draw
appends the original bytes read before the guest resumes. Failed draws
leave the previous records intact. Copy `session.capture()` before
destroying the session or serialize it with `gpu::encode_capture`.

`gpu::decode_capture` checks framing and integrity. `gpu::replay` validates
all ranges, packet and shader inputs, resource versions and synchronization
before calling a synchronous renderer for each decoded frame. Guest buffer
addresses may be zero when mapped. Within one draw, overlapping command,
shader and texture snapshots must agree on every shared byte. A conflict
reports the draw index and guest address of the mismatched byte. A nonzero
renderer status stops execution. A recorded presentation is historical
information and gives replay no presentation credit.

### Synthetic PS5G version 1

All integers are little endian. The four-byte magic `PS5G` is followed
by three 32-bit fields for version, nonzero queue ID and draw count
(1–1,024). Each 192-byte draw has the following layout.

| Byte offset | Contents |
| --- | --- |
| 0 | 64-bit submit and flip guest PCs |
| 16 | 64-bit addresses for command, shader and texture ranges |
| 40 | 18 command words |
| 112 | Three fragment words followed by three vertex words |
| 136 | 16 bytes of linear RGBA8 texels |
| 152 | 64-bit texture version within the queue |
| 160 | Four pairs of 32-bit event kind and fence |

Event kinds are submit (1), complete (2), flip (3), then either headless
discard (4) or confirmed presentation (5). The CLI records headless draws.
The final 32-bit CRC32 covers the entire header and records. It detects
accidental damage and provides no authentication. File diagnostics use
byte offsets. Replay metadata errors use draw indices, synchronization
errors use event indices, and packet or shader errors use word offsets.

`gpu.synthetic.roundtrip` compares each record with the assembled input,
replays each capture twice in fresh processes and compares every pixel byte.
It also checks repeatable M captures and rejects a changed final flip fence
even after CRC repair. Exact output is tested on the same host and Metal
configuration. This synthetic format makes no claim about game submissions.

## Generated video output

Run the display checks from a CPU-enabled Release test build. The buffer
test also runs without CPU support, a display or Metal.

```sh
ctest --test-dir build -R 'video[.]synthetic' -V
build/experiments/gpu/gpu_video --present
```

[Guest V](../../tools/fixtures/video.S) draws three stages of a pixel-art
launch into two guest pages. The guest opens a virtual port using the
same session-local `VideoOut` implementation as Step 5D. It registers
two buffers, fills them with ordinary guest stores and submits flips
for slots 0, 1 and 0 with fences 7, 8 and 9. It checks each returned
completion before continuing. The harness checks the selected buffer,
fence and independent pixel samples on each flip.

The fixed test protocol uses four INT3 sites relative to the embedded
fixture entry. Its registers describe a generated test only. The private
registration and flip ABIs remain unverified.

| Offset | Operation | Arguments | R11 on return |
| --- | --- | --- | --- |
| 64 | Open | RDI, RSI, RDX, RCX supply the supported tuple (255, 0, 0, 0) | Port handle |
| 96 | Register | RDI handle, RSI slot, RDX address, RCX width, RAX height, R11 format | Zero |
| 128 | Flip | RDI handle, RSI slot, RDX fence | Completed fence |
| 160 | Done | Guest has checked the final fence | No resume |

One `services::Display` belongs to one port table and guest memory.
It validates handles with `VideoOut::lookup` and stores the owning handle
and descriptor for each of eight slots. This profile accepts 32×32 linear
RGBA8 (format 1) with a fixed 128-byte pitch. Registration checks the
entire readable range and rejects overlaps. Submission snapshots 4,096
bytes before the guest resumes. An outstanding flip prevents slot reuse
or removal. Fences increase strictly and retire in submission order.
While a presenter runs, the same display rejects nested drains and
direct retirement with `display_presenting`. Other sessions can still drain.

Without `--present`, successful retirement advances only the completion
fence. With the window enabled, the same Metal viewport used by the app
must confirm a drawable before the adapter reports presentation. Failure
releases the queued slot without crediting either fence. The final
headless result is `completed=9 presented=0`. The window result is
`completed=9 presented=9`. Neither run opens a private image.

## Generated compute-to-texture replay

On Apple Silicon, build `gpu_replay` with or without CPU support. The test writes a
generated PS5S v1 submission, runs two fresh processes, checks their complete
readbacks for equality and compares samples against an independent pixel oracle.
Supply an output directory to retain the verified capture, RGBA8 target and preview.

```sh
python3 tests/gpu/compute_draw.py build/experiments/gpu/gpu_replay build/mixed
build/experiments/gpu/gpu_replay build/mixed/mixed.ps5s --compute-draw > build/replay.rgba
cmp build/mixed/mixed.rgba build/replay.rgba
```

The opt-in mode accepts one self-contained generated dispatch followed by one draw.
The table uses SH offsets relative to 0x2c00. Address pairs are low word first.

| Offset | Generated binding |
| --- | --- |
| 0–4 | Clear color, source-over enable, texture address pair and linear RGBA8 tag 1 |
| 8–13 | Vertex program, fragment program and 32×32 RGBA8 target addresses |
| 14–19 | Compute program, four-word input and four-word output addresses |

The dispatch uses four X lanes, Y and Z of one and initiator 0x41. Each lane
XORs one input word with a literal mask and writes the packed result to a
private 2×2 RGBA8 texture. The next encoder in the same Metal command buffer
samples that texture directly. Two in-flight slots retain independent textures
and targets until FIFO retirement. Run `build/experiments/gpu/gpu_mixed_test
--benchmark` to compare with the CPU-transfer control on the same input.
The target is cleared before drawing. Standard output receives its 4,096 bytes
only after successful rendering. The capture is immutable.

These bindings and the XOR/store instruction are fixture conventions. Live
captures, arbitrary RDNA programs, tiled images and presentation are outside
this mode. Existing replay and diagnostic modes keep their original protocols.

## Indexed RDNA 2 compute replay

`gpu_replay CAPTURE.ps5s --rdna-compute > result.bin` returns the complete
destination buffer view after one successful Metal dispatch. The view includes
unchanged padding and inactive records. Errors go to stderr and publish no data.
This offline mode accepts either PS5S origin. It never connects to a guest or
credits a live frame.

The [assembly regression](../../tests/gpu/indexed.s) uses real gfx1030
instruction encodings. The surrounding PS5S and inputs are constructed by the
test. CTest uses checked words. To verify those words independently and run
the assembled bytes with LLVM 19 and an Apple GPU:

```sh
llvm-mc -triple=amdgcn -mcpu=gfx1030 -filetype=obj tests/gpu/indexed.s -o build/indexed.o
llvm-objcopy -O binary --only-section=.text build/indexed.o build/indexed.bin
python3 tests/gpu/rdna_replay.py build/experiments/gpu/gpu_replay build/indexed.bin
```

### Accepted state and instructions

The restricted layout follows the [AMD RDNA 2 ISA](https://www.amd.com/content/dam/amd/en/documents/radeon-tech-docs/instruction-set-architectures/rdna2-shader-instruction-set-architecture.pdf),
the [GFX10.3 register offsets](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/include/asic_reg/gc/gc_10_3_0_offset.h)
and [field masks](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/include/asic_reg/gc/gc_10_3_0_sh_mask.h).
The runtime records the [compute program pair](../../src/runtime/agc_shaders.hpp)
and an [eight-word user-data write](../../src/runtime/agc_direct.hpp).
Interpreting those eight words as two descriptors requires the supported
program and register layout. A matching packet length alone is insufficient.

| SH offset | Required state |
| --- | --- |
| 0x207–209 | One workgroup of 1–1024 local X threads, Y and Z equal to one. Initiator 0x41 counts groups and 0x61 counts threads. |
| 0x20c–20d | Entry in 256-byte units. The remaining captured code range must hold at most 256 words including padding. |
| 0x212–213 | RSRC1 zero and RSRC2 16 for v0–v3 and eight user SGPRs |
| 0x240–247 | Source and destination buffer descriptors with 48-bit base, positive dword-aligned stride, record count and control 0x01014fac |

One indexed DWORD load through s[0:3] is followed by a wait, optional literal
moves and bitwise AND, OR or XOR operations, one indexed DWORD store through
s[4:7] and program end. Local X in v0 remains unchanged. The host gathers
the first dword of each source record and scatters completed results into
a copy of the destination view. Unsupported modifiers, missing ranges,
output aliasing with source or code, and other control flow stop replay.

A live submission needs snapshots for both complete views in addition to
the shader code and register data. Capturing program ranges alone does not
establish buffer contents. Graphics shaders, image descriptors and tiled
textures remain outside this compute path.

## Ordered pixel replay on Metal

The pixel regression runs an assembled GFX10.3 fragment shader twice, first
with a control vertex stage and then with an assembled vertex shader. Each
run starts by writing a scissored region of a 64×64
RGBA8 target. The surface synchronization sequence releases those writes,
waits on a label in the command buffer and acquires the label range followed
by the global range. The second draw samples that target through an image
descriptor and writes another attachment. Omitting the barrier fails with
`missing_acquire`. Replaying a file cannot signal a guest fence or present a frame.

```sh
llvm-mc -triple=amdgcn -mcpu=gfx1030 -filetype=obj tests/gpu/pixel.s -o build/pixel.o
llvm-objcopy -O binary --only-section=.text build/pixel.o build/pixel.bin
llvm-mc -triple=amdgcn -mcpu=gfx1030 -filetype=obj tests/gpu/vertex.s -o build/vertex.o
llvm-objcopy -O binary --only-section=.text build/vertex.o build/vertex.bin
python3 tests/gpu/pixel_replay.py build/experiments/gpu/gpu_replay build/pixel.bin build/pixel build/vertex.bin
build/experiments/gpu/gpu_replay build/pixel/pair.ps5s --rdna-pixel > build/result.rgba
cmp build/pixel/pixel.rgba build/result.rgba
build/experiments/gpu/gpu_replay build/pixel/rectangle.ps5s --rdna-pixel > build/rectangle.rgba
cmp build/pixel/rectangle.rgba build/rectangle.rgba
```

The generated pair binds the vertex entry through SH 0x48–0x49 and requires
RSRC1 and RSRC2 values of 1 and 8. SH 0x4c–0x4f describe a buffer with at
least one record per vertex and a stride of at least 16 bytes. Each draw
reads the current version of the first four dwords of each active record.
An indexed load and wait supply the float32 components for POS0 and PARAM0.
The translated moves set Z to zero and W to one. Changing the XY or UV
bytes reuses the compiled pipeline.
Changing an export's register routing selects a different shader variant.

The test checks both binaries against LLVM output when supplied. The control
and translated pair must produce identical bytes, including untouched pixels.
The test also changes positions and UVs independently so a renderer that always
uses the built-in triangle cannot pass.

The raw XYUV path supports ordered `DRAW_INDEX_AUTO` with three or six vertices and
initiator 2. The six-vertex packet `0xc0012d00, 6, 2` matches the
[Stream 1 adapter](https://github.com/coma8765/gta5-port-macos/pull/149).
The generated rectangle uses two adjacent triangles and checks all 4,096
pixels after the second pass, including their shared edge. The control
vertex shader remains limited to three vertices. Both counts use the same
compiled guest pipeline when only vertex data and count change.

The CLI accepts one generated PS5S with up to 64 triangle-list draws. The fragment
address matches SH 8–9, and SH 10–11 select eight VGPRs and twelve user SGPRs.
The latter hold one linear image descriptor and one normalized nearest
clamp-to-edge sampler. The CX and UC tables bind viewport, scissor,
blend, color attachment and topology. Prior attachment bytes survive outside
the drawn region. The serial reference path takes an owned version at each
binding and reads back completed graphics writes before reuse. The separate
`--compute-draw` path keeps its intermediate texture on the GPU.

A successful run verifies the shader subset and constructed bindings.
It supplies no evidence for a live vertex program, arbitrary tiled resources,
or a complete game frame.

### Interleaved vertex attributes

The six-vertex upload uses two views into the same 192 bytes. A local check
at the validated draw identified formats 77 and 56, with no swizzle flags.
LLVM 19 confirms the GFX10.3 format names. The [test shader](../../tests/gpu/attribute.s)
uses the float4 as clip position and passes two normalized channels to the
pixel stage. Those choices belong to the regression. The guest shader's
interpretation of the channels remains unverified.

| Offset in each 32-byte record | Bound format | Bytes fetched |
| --- | --- | --- |
| 0 | 32_32_32_32_FLOAT | 16 |
| 16 | 8_8_8_8_UNORM | 4 |
| 20 | Padding | 0 |

The generated typed replay also accepts `0xc0012d00, 24, 2`, matching the
[streamed draw](https://github.com/coma8765/gta5-port-macos/pull/166).
Both descriptors must advertise [76,800 records](https://github.com/coma8765/gta5-port-macos/pull/162)
from a 300 × 8 KiB allocation. Replay checks the first 24 complete strides
(768 bytes) and reads 480 bytes of attributes. The generated `streamed.ps5s`
draws four quadrants and checks that changing UVs on the last six vertices
affects only the last quadrant. The fixture uses the same two formats as the
first upload. The guest shader's use of these fields remains unverified.

The [next stream draw](https://github.com/coma8765/gta5-port-macos/pull/176)
uses the observed UC offset `0x24a` with value 24 and issues `0xc0012d00, 12, 2`. In the generated
typed replay, both descriptors still point to the original allocation.
Resolve records 24 through 35 at byte offset 768, check their 384-byte extent
and pack 240 bytes for Metal. The Metal vertex ID starts at zero because the
CPU already applied the base when selecting the records. The generated
`following.ps5s` exercises the 24-record draw followed by this 12-record draw.
Other base and count combinations remain unsupported.

For offline inspection, supply the address of a standalone 32-byte descriptor
snapshot in a PS5S file. The diagnostic checks both views and writes six
packed records, preserving the float bits and the original channel bytes.
It accepts decimal or hexadecimal addresses and performs no draw.

```sh
build/experiments/gpu/gpu_replay "$capture" --vertex-attributes "$address" > build/attributes.bin
```

The generated replay instead binds both descriptors directly through SH
0x4c–0x53 with RSRC1 and RSRC2 set to 2 and 16. After assembling the pixel
and vertex controls above, verify the two typed fetches independently.

```sh
llvm-mc -triple=amdgcn -mcpu=gfx1030 -filetype=obj tests/gpu/attribute.s -o build/attribute.o
llvm-objcopy -O binary --only-section=.text build/attribute.o build/attribute.bin
python3 tests/gpu/pixel_replay.py build/experiments/gpu/gpu_replay build/pixel.bin build/pixel build/vertex.bin build/attribute.bin
build/experiments/gpu/gpu_replay build/pixel/attributes.ps5s --rdna-pixel > build/typed.rgba
cmp build/pixel/rectangle.rgba build/typed.rgba
```

### Interpolated fragment probe

`gpu_interpolation_metal` accepts one little-endian GFX10.3 fragment entry
from its first instruction through `s_endpgm`. A registered code allocation
can include other data beyond that boundary. Resolve the entry from its
verified LO/HI pair and decode instructions through the terminator before
supplying a file. Keep local shader binaries out of source control.

The probe expects perspective color in ATTR0, UV in ATTR1.xy, the image in
s[0:7], the sampler in s[8:11] and the parameter base in s12. It supplies
controlled vertices and a 4×4 RGBA8 texture. Metal samples with normalized
nearest coordinates, multiplies by the interpolated color and applies the
compressed export's round-toward-zero conversion. The host checks all four
channels of all 256 pixels against a separate numeric reference.

```sh
cmake --build build --target gpu_interpolation_metal --parallel 6
llvm-mc -triple=amdgcn -mcpu=gfx1030 -filetype=obj tests/gpu/interpolation.s -o build/interpolation.o
llvm-objcopy -O binary --only-section=.text build/interpolation.o build/interpolation.bin
run=$(mktemp -d)
probe=build/experiments/gpu/gpu_interpolation_metal
"$probe" build/interpolation.bin "$run/control.rgba"
"$probe" "$FRAGMENT_ENTRY" "$run/fragment.rgba"
cmp "$run/control.rgba" "$run/fragment.rgba"
```

The optional output path must be new. Successful comparison establishes
fragment behavior for these inputs. It gives no evidence of driver submission,
the original draw's vertex processing, texture contents or presentation.

To select a program from a resource-backed PS5S capture, give the zero-based
automatic draw index as a decimal integer. Use a fresh output path.

```sh
run=$(mktemp -d)
build/experiments/gpu/gpu_interpolation_metal --submission "$capture" 0 "$run/fragment.rgba"
```

The probe follows consecutive program LO/HI pairs from indirect SH tables
through the selected draw. It matches a relocated pixel header and selects
the supported 29-word entry within the corresponding code allocation.
It rejects direct overrides, split pairs, ambiguous headers and incomplete
code. A registration earlier in the table cannot substitute for the last
binding. Other packets are inspected for structure only. The input must
have empty dedicated shader fields. Only the shader comes from the capture.
The same controlled vertices, texture and numeric check apply.

### Masked fragment probe

`gpu_masked_metal` checks the supported wave64 color-key program. Its
normal export ends at word 39. An empty execution mask branches over that
terminator to a disabled export and a second terminator. Supply the complete
43-word entry or let the probe select it from the recorded SH binding.

```sh
cmake --build build --target gpu_masked_metal --parallel 6
llvm-mc -triple=amdgcn -mcpu=gfx1030 -mattr=+wavefrontsize64 -filetype=obj tests/gpu/masked.s -o build/masked.o
llvm-objcopy -O binary --only-section=.text build/masked.o build/masked.bin
run=$(mktemp -d)
probe=build/experiments/gpu/gpu_masked_metal
"$probe" build/masked.bin "$run/control.rgba"
"$probe" --submission "$capture" "$draw_index" "$run/selected.rgba"
```

Draw indices start at zero. The control uses a cyan key. Compare outputs
only for equivalent keys and channel routing. Each run checks the original
target bytes at discarded pixels and numeric products at surviving pixels.
RGB equality is tested before modulation and ignores alpha. The saved
16×16 RGBA8 image is the mixed case with generated vertices and texture.
No queue submission or original frame is established by this comparison.

See [registered shader replay](OBSERVED.md) for the PS5S dependency audit,
offscreen Metal controls and the remaining live capture requirements.

See [continuous execution](CONTINUOUS.md) for native texture ownership,
consumer retirement and the generated 120-frame benchmark.
