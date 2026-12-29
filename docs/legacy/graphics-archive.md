# Offline graphics shader investigation

Use a trusted local unencrypted UE4 v9 package matching the PS5 frozen
index layout tested on Pathless v2. Keep the output directory private and
outside all Git worktrees. The Python tool uses the system liblz4 library.
The optional C++23 diagnostic builds on Apple silicon from an existing
[AnyPS5 checkout](https://github.com/boykopovar/AnyPS5/tree/7251c7a862859da6026950850db2287ae027ba14/core/shader/recompiler).
No guest runtime, Vulkan device or compiler cache is required.

```sh
python3 tools/extract_graphics.py "$PAK" "$PRIVATE/graphics"
cmake -S tools/anyps5 -B "$PRIVATE/frontend" -DARCHIVE_IR_ONLY=ON \
    -DANYPS5_ROOT="$ANYPS5_ROOT"
cmake --build "$PRIVATE/frontend" --parallel
"$PRIVATE/frontend/archive_ir" "$PRIVATE"/graphics/*.bin > "$PRIVATE/ir.csv"
```

The extractor checks the global cache index entry against the package
header and payload digest. It scans for literal AGC signatures in length-
prefixed LZ4 blocks and checks the inner and outer sizes. It can miss
compressed signatures or larger blocks. A match identifies a candidate
allocation, not a runtime binding. The CSV offset is the compressed block
start relative to the global cache. Each .header file retains the serialized
header. Each .bin file retains the entire allocation, including possible
padding and metadata. The first S_ENDPGM word is diagnostic only.

## Measured frontend coverage

| AGC stage | Records | Distinct allocation hashes | Wave32 IR | Wave64 IR |
| --- | ---: | ---: | ---: | ---: |
| Pixel (1) | 836 | 834 | 836 | 836 |
| Primitive (2) tested as vertex | 96 | 96 | 96 | 96 |

The pinned frontend decoded each allocation without Invalid or Unsupported
instructions, built its control-flow graph and produced nonempty IR. A missing
stage input structure caused translation to reject both stages. For the table
we supplied default-initialized stage structures, set vertex user data base
to s8 and tried both wave sizes. These are diagnostic assumptions. Neither
wave size nor a vertex passthrough route is established by a successful probe.
The probe reports per-file failures on stderr and returns nonzero on failure.
It stops before resource specialization, SPIR-V emission and execution.
The results do not establish Metal support or identify a shader used by a draw.

## What to adapt from AnyPS5

Paths below are relative to the pinned core/shader/recompiler directory.

1. **Decode and control flow.** Recompiler.cpp builds the frontend from
   RdnaInstructionDecoder and GraphBuilder. Preserve branch targets and
   literal boundaries. Cutting the allocation at the first apparent end
   can discard reachable blocks. InstructionTranslator lowers register
   operations to IR using the stage, wave size, user data layout and
   graphics input metadata. Reuse the same instruction frontend across
   graphics profiles while keeping replay validation separate.
2. **Geometry.** Translation/src/InstructionTranslator.cpp initializes v5
   from the vertex index on the nonlegacy vertex path. For record 388767,
   the index feeds bit operations, conversion and VMadF32. The vector
   translator preserves separate product rounding for this form. Record
   2738707 exports position W equal to zero. Preserve it. In
   ControlFlowInstructions.cpp the GS allocation message becomes
   MeshAllocate only in the mesh stage. AttributeInstructions.cpp preserves
   the export target and EXEC mask. SpirvModuleEmitter.cpp handles primitive
   indices on the mesh route. Require evidence of passthrough before using
   a Metal vertex function that omits explicit primitive allocation.
3. **Pixel exports.** Record 881570 reads P0 of attribute 0 with
   V_INTERP_MOV_F32. The vertex order matters. The two enabled output
   components can mean RG or RA depending on the target mode. Records
   389514 and 3203271 use compressed exports. ExportVector in
   SpirvBackend/src/SpirvModuleEmitter.cpp consults the MRT mode and packing
   specialization to select half, normalized or integer conversion. Keep
   packed bits in IR until the target is known.
4. **Bindings.** Recompiler.cpp prepares DescriptorBindingBuilder plans
   from the compiled layout, stage info and a resource snapshot. The Metal
   replay side needs a captured draw with shader addresses, SGPRs, buffer
   and image descriptors, samplers, vertex fetch state, interpolator settings
   and render-target modes. Resolve those against owned submission memory
   before binding shared resources. Keep the existing first_draw tool for
   captured requests. The archive probe never synthesizes a draw or writes
   guest memory.

## Metal replay diagnostic

The optional Apple silicon target uses the pinned AnyPS5 **decoder** and
lowers a checked subset of decoded instructions directly to Metal. It does
not compile arbitrary AnyPS5 IR. The ordinary build and the live renderer
have no dependency on this checkout. Use an existing local source tree at
the pinned revision, a C++23 compiler and the extracted private directory.

```sh
umask 077
cmake -S . -B build-metal -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF \
    -DPS5_ARCHIVE_METAL=ON -DANYPS5_ROOT="$ANYPS5_ROOT"
cmake --build build-metal --parallel
ctest --test-dir build-metal -R 'gpu.archive' --output-on-failure
replay=build-metal/experiments/gpu/gpu_replay
"$replay" "$PRIVATE/graphics" --check-graphics > "$PRIVATE/metal.csv"
```

The scan selects the float interpretation of compressed exports (mode 4)
and full float exports (mode 9) as explicit experiments. A compiled row
requires Metal library creation and function lookup. Unsupported rows
record the first rejection, with a byte PC and pinned RdnaOpcode ordinal
where available. They do not imply failures of the reference frontend.
A Metal compiler error fails the scan.

### Reproduce one linked draw

These filenames identify two independently extracted records from the
tested archive. Their pairing, constants, export mode and triangle-list
state are generated. No evidence associates them with a particular game
draw. The fixture builder uses the supplied allocations unchanged.

```sh
python3 tools/anyps5/archive_fixture.py \
    "$PRIVATE/graphics/primitive-384265.bin" "$PRIVATE/graphics/pixel-381126.bin" \
    "$PRIVATE/pair.ps5s" --mode 4 --rgba 0.25 0.5 0.75 1 --depth 0.5
"$replay" "$PRIVATE/pair.ps5s" --probe-graphics > "$PRIVATE/pair.rgba32f"
```

The probe returns an 8×8 row-major little-endian RGBA32Float readback
(1024 bytes). This example writes the supplied color to 28 texels and
leaves 36 at transparent clear. A depth of 2 clips the triangle. The
diagnostic accepts generated PS5S only, one final DRAW_INDEX_AUTO with
three vertices, explicit SH program addresses, UC triangle topology and
CX color mode. There is no queue retirement, presentation or guest write.
Use --render for supported captured frames.

### Integration contract

* Link archive_metal and call archive_graphics::probe_draw in
  tools/anyps5/archive_replay.hpp with a reduced event, two owned stage
  allocations at the programmed entries and current Snapshot views.
  The caller must verify passthrough topology, nonlegacy vertex and instance
  IDs, one instance, full pixel EXEC and float export interpretation.
  The fixed diagnostic raster state excludes blending, depth tests and
  indexed fetches. Unsupported draws fail before dispatch.
* The vertex emitter checks NGG allocation, primitive export and mask order.
  It tracks shifts, bitfields, integer arithmetic, conditional selection,
  conversions, separate-rounding MAD, position and sequential PARAM exports.
  The fragment emitter checks the supplied component masks, tracks P1/P2
  pairs or flat P0, whole-quad regions, partial VM waits, image results,
  multiplication, multiply-accumulate, RTZ packing and MRT0 export.
* SH 0x8c and 0x0c start the vertex and pixel user-data prefixes. Vertex
  s8 and pixel s0 map to separate Metal stages. For interpolation, set
  SH 0x0b USER_SGPR to the pixel prefix length. M0 must come from the next
  SGPR. Supply CX 0x1b3 and 0x1b4 as 2 for perspective center, or 0x302
  with v2:v3 pixel XY. Supply the interpolator count at CX 0x1b6 and
  identity routing at CX 0x191+i, adding bit 10 for flat attributes.
  The fixed triangle uses the first vertex for P0.
* ScalarMemory tracks the defining load and pending state of each descriptor
  word. A Read names a root SGPR or an earlier load plus a word index.
  bind resolves each dependency in order against owned snapshot ranges.
  S_LOAD uses aligned pointers. S_BUFFER_LOAD requires a checked stride-16
  identity float4 V# with sufficient extent. Indirect and raw reads borrow
  exact spans. Direct buffer reads retain offsets into a shared prefix.
  Keep snapshots alive through the synchronous return.
* Each distinct T#/S# pair in MetalStage.samples uses the same zero-based
  texture and sampler slot. resolve_image checks a single-level linear
  RGBA8Unorm view, padded rows and normalized nearest clamp. Each texture
  is populated directly from the snapshot into shared storage. No staging
  blit is needed. The emitter accepts implicit derivatives in whole-quad
  regions, explicit LOD, level zero and selected non-sequential addresses.
  Supported ALU forms include scalar literals, whole-word SDWA selection,
  min/max including three operands, sine and cosine in turns, SDWA output scaling, reciprocal, log/exp, square roots, fused and separately rounded
  multiply-adds. Generated finite-input checks do not establish exceptional
  value, denormal or rounding equivalence across devices.

### Compatibility matrix

Each readback counts a record with at least one matching GPU export or
attachment under generated inputs on an Apple M3 Pro. The archive has
932 records including two repeated pixel allocation hashes. All 222
direct checks overlap the AnyPS5 column. The previous union was 273.

| Stage | Validated SPIR-V | Metal functions | AnyPS5 readback | Direct readback |
| --- | ---: | ---: | ---: | ---: |
| Primitive | 96 | 46 vertex + 50 kernels | 96 | 11 |
| Pixel | 836 | 836 fragment | 836 | 211 |
| Total | 932 | 932 | 932 | 222 |

The [AnyPS5 backend](../../tools/anyps5/archive-spirv.md) feeds the
[draw bridge](../../tools/anyps5/metal/execution.md). We checked 15 primitive
records through draws and 81 via [vertex capture](../../tools/anyps5/metal/wave-dispatch.md),
including 73 with [physical reads](../../tools/anyps5/metal/physical-reads.md).
For pixels we used 379 ordinary draws and 457 [sparse quad](../../tools/anyps5/metal/wave-quad.md)
probes. See the [uniform reference](../../tools/anyps5/metal/uniform-reference.md)
for the subset checked by instruction interpretation.

The direct decoder first rejects 42 primitive records at SBfeU32 and 25 at
SNop. The most frequent pixel rejections are SMovB32 (110), VCvtU32F32
(103), VRndneF32 (74), VCmpNeqF32 (45) and SBfmB32 (44). These include operand restrictions.

For an indirect three-texture case the direct path reads a V# at table
offset 32, two floats at byte offset 0x838 and sampler descriptors at
offsets 0 and 16. The bridge uses the compiler runtime block and separately
supplied Metal resources. Both paths matched 128 texels across two scales
with patterned inputs and pixel XY enabled. Other fixtures used uniform
textures and constant attributes, so they do not test arbitrary gradients.
The bridge also verified independent values on up to eight render targets.

All 17 fixed-index MSAA color probes and 15 packed-selector color probes
matched generated references. Out-of-range selectors failed on all 15.
Four color probes and one depth probe used eight supplied sample planes
as array layers on a device without native 8x support. Three other depth
probes used native multisample textures. A write-only image probe varied
its buffer inputs. These are separate invocation profiles. They do not
establish the original render state.

#### Limits of the checks

Some inputs take an early exit or export zero against a distinct clear
color. Nine quad checks needed full triangle coverage. For 138367, 157322,
196756, 197801, 311932 and 314661 we checked the initial zero color export.
Later stores and atomics remain unverified.

Other inputs expose differences. At 2426669 the values 0.125, 0.5 and 1
matched, while 2 differed by one FP32 step. For 4263118 the AnyPS5 path
matched at 0.125 and 0.25 but differed by one FP16 step at 0.5. Other
examples include half precision differences at 1685449 and 2332458 and
signed zero at 886603. At 1813924 and 1882502 zero bounds passed but
alternate comparison-depth fixtures produced Metal errors.

These results leave general input equivalence, fully populated fragment
waves, original stage pairings, draw-time resources and gameplay pixels open.
