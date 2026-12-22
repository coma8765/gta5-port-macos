# Dense fragment wave64 probe

```sh
dense_fragment --self-test
dense_fragment fragment.spv resources --timing > tile.rgba32f
```

Use validated logical-address fragment SPIR-V from the pinned translator.
Supply the same fragment resources as `execute_draw` plus
`resources/fragment.varying.0`, 64 pre-interpolated float4 values in row-major
8×8 order (1024 bytes, little-endian IEEE binary32). Standard output is a tile
of the same shape, containing color attachment zero. A terminal discard leaves
the corresponding cleared pixel zero. There is no blending, depth or stencil.
The caller must supply a fully covered tile with no helper invocations. A tile
does not reproduce a partially covered triangle or its wave membership.

The optional timing mode checks identical readback across three warmups and
21 measured dispatches. GPU command-buffer times in microseconds go to stderr.
They include a single compute dispatch and exclude translation, pipeline creation,
CPU setup and readback checks. Exit 77 indicates no Metal device.

## Integration

After the loop-mask pass, pass the result of the shared `bridge::translate` to
`bridge::dense_source`. Use the original fragment reflection and set
`plan.kernel = true` for compute binding. Reserve shared Metal buffers 28 for
output and 29 for location zero. Dispatch exactly one 64-thread group on a
SIMD32 device. Consecutive groups of four logical lanes cover 2×2 quads.
The ballot combines two SIMD reductions through alternating pairs of
threadgroup masks. Each participating thread reads the same two 32-bit words.
The self-test checks both words, lane order and rejection of a divergent vote.

This probe depends on the pinned SPIRV-Cross structured MSL form. Use it only
for the supported profile with one float4 varying and output, read-only
resources, explicit texture levels, and ballot as the only subgroup operation.
Votes may occur at top level, under a recognized wave-uniform mask test or in
a canonical counted loop. Unsupported control or binding shapes can fail
translation. Keep the original draw route for unsupported profiles. This
standalone compute probe does not perform rasterization or select shaders by ID.
