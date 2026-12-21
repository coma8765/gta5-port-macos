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
  The fixed diagnostic raster state excludes blending, depth tests,
  interpolants, texture access and indexed fetches. Keep unsupported draws
  on the existing diagnostic path. No fallback color is generated.
* The vertex emitter verifies NGG allocation, mask and primitive export
  ordering. It tracks integer shifts, masks, conversions, separate-rounding
  MAD and a checked scalar load through VCC_LO. Only position is linked.
  The fragment emitter tracks moves, bit reversal, scalar loads and waits,
  packed RTZ half conversion and MRT0 export. It accepts no varying inputs.
* SH 0x8c and 0x0c start the vertex and pixel user-data prefixes. Vertex
  s8 and pixel s0 map to separate Metal stage slots. A direct V# must have
  stride 16, identity float4 format and sufficient recorded extent for
  every load. The binder borrows the smallest required prefix per slot,
  keeping original byte offsets. Metal uses shared storage or inline
  constants. The caller retains snapshot ownership until the synchronous
  call returns. Reject missing ranges, aliases, stale or missing register
  state and unsupported forms before encoding work.

### Measured limits

| Stage | Compiled records | First rejections by frequency |
| --- | ---: | --- |
| Primitive | 6 / 96 | S_LOAD_DWORDX2 (52), S_LOAD_DWORD (14), S_LOAD_DWORDX4 (4) |
| Pixel | 13 / 836 | S_MOV_B32 (508), S_LOAD_DWORDX4 (179), S_BUFFER_LOAD_DWORDX2 (43) |

The counts refer to first rejected **forms**, including unsupported operands
and data dependencies. Indirect scalar memory needs bounded guest pointers.
Pixel M0 setup needs the associated interpolation and vertex ordering state.

All 78 combinations of the six and thirteen records were linked and run
offscreen on Apple silicon. Repeating four resource-reading pixel records
with changed inputs across all six vertices gave 102 cases. Readback matched
the expected coverage and constant or descriptor-sourced values, including
degenerate draws. This measures shader compatibility under the diagnostic
contract only. The other 913 records have no Metal translation in this path.
