# Offline SPIR-V to Metal stage check

Use the trusted, validated modules from the [archive SPIR-V diagnostic](../archive-spirv.md).
The compiler uses the archive diagnostic's assumed stage configuration. It
checks whether SPIRV-Cross can lower a single graphics entry and Metal can
compile a library and return a function of the expected stage. It never
creates a render pipeline, binds draw resources or executes a shader.

Use macOS 15 or newer and a native Apple silicon build of SPIRV-Cross at
`d8e3e2b141b8c8a167b2e3984736a6baacff316c`. Set `SPIRV_CROSS_ROOT` to its
clean source checkout, `SPIRV_CROSS_BUILD` to the directory containing
the core, GLSL and MSL static libraries, and `PRIVATE` to the same private
directory used for SPIR-V generation. To register the generated regression
test, put `spirv-as` on PATH or supply `-DSPIRV_AS=/absolute/path/to/spirv-as`.

```sh
cmake -S tools/anyps5/metal -B "$PRIVATE/metal-build" \
  -DCMAKE_BUILD_TYPE=Release -DSPIRV_CROSS_ROOT="$SPIRV_CROSS_ROOT" \
  -DSPIRV_CROSS_BUILD="$SPIRV_CROSS_BUILD"
cmake --build "$PRIVATE/metal-build" --target compile_modules
ctest --test-dir "$PRIVATE/metal-build" --output-on-failure
"$PRIVATE/metal-build/compile_modules" "$PRIVATE/modules/"*.spv > "$PRIVATE/metal.log"
```

Each line ends in `ok` or `ok vertex-kernel`, or contains `error` followed by a diagnostic.
A failed module leaves the remaining checks enabled. Exit code 1 reports
one or more failures, 2 reports missing arguments, and 77 indicates no Metal
device. Keep all modules and diagnostics outside the repository.

## Apple silicon results

| Stage | Modules | Metal functions | Unsupported |
| --- | ---: | ---: | ---: |
| Pixel | 836 | 836 | 0 |
| Primitive as vertex | 46 | 46 | 0 |
| Primitive as compute kernel | 50 | 50 | 0 |

The 932 module stems matched the verified Pathless archive inventory.
The checker detects active SubgroupLocalInvocationId inputs in vertex
modules. For these, SPIRV-Cross generates a vertex-to-buffer kernel via
`vertex_for_tessellation`. It keeps subgroup operations and the diagnostic
checks compute pipeline creation. A kernel cannot be linked directly as
a vertex function. Replay would need verified lane width, dispatch geometry,
output buffer layout and a matching raster pass. No wave64 equivalence is
inferred from the host SIMD width.

Six fragment modules originally failed because the SPIRV-Cross buffer
size table at index 25 collided with expanded storage descriptors.
The checker reserves index 30 for that table and uses MSL 3.1 with safe
math. The generated assembly fixture queries a runtime array length through
a 26-element descriptor array. It reproduces the old collision and compiles
with the new slot. This setting applies only to this diagnostic. Integration
would require the same resource layout and actual buffer lengths at replay.
