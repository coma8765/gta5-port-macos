# Sparse wave64 fragment diagnostics

Use trusted, validated fragment SPIR-V, paired sidecars and checked inputs
from the [draw bridge](execution.md). No guest runtime is needed.

```sh
execute_draw --wave-quad 60 --plans fragment.spv
execute_draw --wave-quad 60 vertex.spv fragment.spv resources > pixels.bin
```

Each aligned 2×2 raster quad forms a **separate guest wave** with 60
inactive lanes plus any uncovered samples. The first guest lane can be
0, 4, …, 60. Pass the same base to `bridge::prepare` for the fragment
only. The default draw still rejects unproven subgroup behavior.

For eligible modules the bridge draws all 16 quads in one 8×8 pass.
It assigns guest lanes by integer pixel parity. Each live invocation
contributes its predicate bit at the guest offset within its word. Metal
`quad_or` combines those bits inside each raster quad. Helper invocations
contribute zero. Both low and high words are supported. The least-significant
set bit scan uses the occupied word.

Use `--wave-quad-reference BASE` or set the final `reference` parameter of
`prepare` to true for the original 16 scissored passes, one vote per bit.
The bridge also keeps that route when independent execution is uncertain,
including shared stores. Raster derivatives remain in the fragment stage.
Vertex stages with possible shared writes also retain
16 draws to preserve the number of vertex invocations. Use the
[dense probe](dense_fragment.md) only for fully covered 64-lane inputs.

For recognized packed quad permutations and first-active-lane reads,
each source contributes its value to a quad-local OR and other lanes
contribute zero. The shader selects among these gathered values using
its original guest index. Unrecognized shuffle indices fail translation.

The host must execute the raster quad together. Run the generated
`metal.wave_quad` test before interpreting results. It compares both paths for full and
partially covered quads, masks, permutation, first-active reads and both
guest words at bases 0, 28, 32 and 60. As with SPIR-V, a shuffle from an
inactive invocation has undefined results. Use inputs where required
sources participate. There is no communication between adjacent quads.
This profile cannot establish equivalence for a fully populated wave64,
arbitrary divergence, guest quad placement or captured gameplay state.

The ordinary color readback format applies. A discard-only fragment
returns the actual depth plane. Covered survivors write interpolated
depth with comparison always and killed or uncovered samples retain the
clear value of one. No output is added to the shader.

## Optional input formats

A texture marked `[depth32]` takes 64 little-endian floats per layer
in [0, 1], including eight layers for `[2d-array]`. The CLI uses nearest
clamp and less-equal comparison. The private depth resource receives one
upload from shared storage. API users provide their own texture and
sampler state. For a plain 2D color slot without the default RGBA8 file,
the CLI accepts `fragment.texture.N.rgba32f` or its vertex counterpart.
Supply exactly 64 RGBA float tuples. This preserves packed bit patterns
through integer-coordinate reads.

## Controlled readbacks

For a family of comparison samplers the scalar buffer pair at byte
offset 0x180 or 0x184 controls the exported attenuation. With second
word zero and a finite comparison result, the multiply-add clamps to
0.5. Squaring and subtracting one gives −0.75. For first word a, the
exported pair equals sqrt(1 − 0.75a) truncated to half precision.
The two probes used a = 0 and a = 0.5. Expected blue and alpha values
were 1 and 0.79052734375 respectively, with red and green both one.
The optional second branch was skipped by choosing a material nibble
different from five. These probes check loads, control flow and exports.
The zero slope makes them insensitive to comparison filtering itself.

To distinguish zero exports from untouched color pixels, append
`--clear-sentinel` after the base. It clears every color plane to
(0.25, 0.5, 0.75, 1). A successful check compares every covered and
uncovered pixel. Some loop-containing modules took early exits under
these fixtures. Those checks establish only the selected paths. In a
separate counted texture loop, supplied counts 2, 4, 6 and 8 produced
one through four accumulations in column zero while the other columns
read a single texel. A bounded CPU reference for a nested integration
loop used a 300,000-instruction guard per invocation. Reaching the
guard fails validation.
