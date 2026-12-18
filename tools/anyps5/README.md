# First draw compiler bridge

This optional offline tool reduces a real PS5S submission, selects its first draw,
resolves Main/Vertex and Fragment programs, decodes captured vertex descriptors,
and invokes the pinned AnyPS5 recompiler with bounded request memory.
It uses the existing two-descriptor generic vertex range policy and fails closed
when metadata or owned bytes are missing. It does not render a frame.

Build with an existing x86_64 private compiler slice from AnyPS5
`7251c7a862859da6026950850db2287ae027ba14`:

```sh
cmake -S tools/anyps5 -B /private/tmp/first-draw-build \
  -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_BUILD_TYPE=Release \
  -DANYPS5_ROOT=/path/to/pinned/AnyPS5 \
  -DANYPS5_BUILD=/path/to/private/compiler/build
cmake --build /private/tmp/first-draw-build -j4
/private/tmp/first-draw-build/first_draw /private/path/input.ps5s
ANYPS5_NO_SHADER_CACHE=1 /private/tmp/first-draw-build/first_draw \
  --compile /private/path/input.ps5s /private/path/vertex.spv
spirv-val --target-env vulkan1.1 /private/path/vertex.spv
```

The compiler slice must provide `libshader_recompiler_private.a`,
`liblibc.dylib`, and the glslang SPIRV and glslang static libraries.
The capture decoder is rebuilt from this checkout rather than imported from an
unrelated build. The metadata mode never invokes the compiler. Compile errors
return nonzero and retain the compiler diagnostic. Artifact paths are optional;
keep derived shader binaries private with their source captures.

The bridge currently exports the vertex module only. Pipeline assembly,
fragment interface validation, SPIR-V to Metal translation, resource binding,
and presentation remain separate integration work. A compile success is not
proof of pixels or a Metal-compatible pipeline.
