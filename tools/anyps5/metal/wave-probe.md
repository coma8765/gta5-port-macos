# Vertex subgroup execution probe

Build the [Metal tools](compile-modules.md) with `spirv-as` available and
use trusted, validated [archive modules](../archive-spirv.md).

```sh
cmake --build "$PRIVATE/metal-build" --target wave_probe
ctest --test-dir "$PRIVATE/metal-build" -R wave_probe --output-on-failure
"$PRIVATE/metal-build/wave_probe" "$PRIVATE/modules/"primitive-*.spv
```

The probe expects default wave64 archive modules. It checks SPIR-V stage
inputs, logical addressing, Metal SIMD width, threadgroup capacity and the
reflected output layout before dispatch. Only a single complete wave with
a lane-ID input and one float4 position per lane at buffer 28 is supported.
The Metal stage-in region matches the grid so the generated bounds check
sees every lane. The probe reads the output in shared memory. A rejection
returns 1 and leaves subsequent checks enabled. No Metal device returns 77.

The generated `--self-test vertex_lane.spv` fixture uses wave32 and verifies
all 32 positions against the lane index. The same module under the archive
wave64 contract fails before dispatch on this Apple silicon host.

## Archive observations

All 96 primitive headers set VGT_SHADER_STAGES_EN (0x2d5) to 0x02002000.
All 836 pixel headers have bit 15 clear in SPI_PS_IN_CONTROL (0x1b6).
The [pinned AnyPS5 stage decoder](https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceAgcDriver/Graphics/src/State.cpp#L1438)
selects wave64 for both. These are header defaults. Replay needs the actual
draw registers.

Of the 96 primitive modules, 46 are ordinary vertex functions. All 50
subgroup kernels compiled but required wave64 on a 32-lane device and
had two to six unbound input resources. Of those, 46 also used physical
addressing. This width probe did not dispatch archive kernels. See
[wave64 vertex capture](wave-dispatch.md) for two-group execution.

For a compile-only comparison, use a separate output directory.

```sh
mkdir "$PRIVATE/wave32"
"$PRIVATE/spirv-build/archive_spirv" --invocation --wave32 "$PRIVATE/wave32" "$PRIVATE/graphics/"primitive-*.bin
for f in "$PRIVATE/wave32/"*.spv; do spirv-val --target-env vulkan1.1 "$f" || exit 1; done
"$PRIVATE/metal-build/compile_modules" "$PRIVATE/wave32/"*.spv
```

All 96 diagnostic modules passed structural validation and compiled on
Metal. Changing the assumed width changed 71 modules. These overrides
cannot establish equivalent wave64 behavior or supply missing bindings.
