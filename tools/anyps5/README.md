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
  --compile /private/path/input.ps5s /private/path/vertex.spv /private/path/vertex.json
spirv-val --target-env vulkan1.1 /private/path/vertex.spv
```

The compiler slice must provide `libshader_recompiler_private.a`,
`liblibc.dylib`, and the glslang SPIRV and glslang static libraries.
The capture decoder is rebuilt from this checkout rather than imported from an
unrelated build. The metadata mode never invokes the compiler. Compile errors
return nonzero and retain the compiler diagnostic. Artifact paths are optional;
keep derived shader binaries private with their source captures.

Use `first_draw --pair CAPTURE.ps5s NEW_DIRECTORY` to compile Main/Vertex and
Fragment in one invocation from the same reduced first draw. It writes
`vertex.spv`, `vertex.json`, `fragment.spv`, and `fragment.json` under the new
directory. Use a private parent directory and set `umask 077`. Consume the pair
only after a zero exit and validate both modules. Each sidecar comes from the
same recompiler result as its module and uses schema version 2. The sidecar also records SHA-256 of the
exact capture and emitted module, the guest entry address, and the queue,
sequence, and packet word offset that identify the draw. Push constants use a
separate stage binding with byte offset zero.

The sidecar includes the entry point, draw range, input and varying locations,
vertex attribute V# words, per-stage descriptor slots and guest descriptor
words, specialization constants, and push constants as an ordered byte array.
Descriptor kind, role, and image shape are enum ordinals from the pinned
Recompiler.hpp. Guest storage-buffer descriptors contain four dwords per
element. The per-element read, written, and atomic arrays carry the compiler's
classification. A nonzero read bound is in bytes. Guest buffer alignment offsets
are packed as bytes starting at `memory_offset_dword * 4` in the stage push
constants when push constants are present. A renderer must map that ABI and the
descriptor arrays through its SPIR-V translator and verify backing ranges
against the captured resources before issuing the draw.
