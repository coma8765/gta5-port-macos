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
