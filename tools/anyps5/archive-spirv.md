# Offline archive SPIR-V diagnostic

For checked Metal execution and compiler sidecars, see the [draw bridge](metal/execution.md).

The optional `archive_spirv` target compiles unrelocated AGC graphics
allocations with AnyPS5 revision `7251c7a862859da6026950850db2287ae027ba14`.
Use a trusted local checkout, a matching private compiler build containing
`libshader_recompiler_private.a` and the glslang static libraries, and an
existing local SPIRV-Tools installation. The target omits the AnyPS5
`liblibc.dylib` dependency. It runs independently of Metal replay.

From the repository root, set `ANYPS5_ROOT` and `ANYPS5_BUILD` to absolute
paths and `PRIVATE` to a private directory outside the checkout. These
commands assume the x86_64 compiler slice and Rosetta on Apple Silicon.

```sh
cmake -S tools/anyps5 -B "$PRIVATE/spirv-build" \
  -DARCHIVE_SPIRV_ONLY=ON -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=x86_64 \
  -DANYPS5_ROOT="$ANYPS5_ROOT" -DANYPS5_BUILD="$ANYPS5_BUILD"
cmake --build "$PRIVATE/spirv-build" --target archive_spirv
python3 tools/extract_graphics.py "$PAK" "$PRIVATE/graphics"
mkdir "$PRIVATE/modules"
"$PRIVATE/spirv-build/archive_spirv" "$PRIVATE/modules" "$PRIVATE/graphics/"*.bin
for file in "$PRIVATE/modules/"*.spv; do
  spirv-val --target-env vulkan1.1 "$file" || exit 1
done
```

For one record, replace the glob with its `.bin` path. The same-stem
`.header` must accompany it. The tool checks stage, sizes and relative
sections before compiling. It disables disk caching, checks the SPIR-V
header, and creates a new same-stem `.spv` file without overwriting existing
files. A failed record is reported on stderr and processing continues.
Exit status 1 means at least one failure and 2 indicates a setup error.
Keep inputs, generated modules and logs private.

The diagnostic uses registration modules, a generated three-vertex draw,
wave64, zero user data, vertex user base 8 and pixel user base 0. Pixel
compilation assumes target 0 mode 4, perspective center and identity
interpolator routing using the header input count. The synthetic context
does not recover actual draw state. Successful validation establishes
SPIR-V structural compatibility for that context only. It cannot verify
resource contents, linkage, Metal compilation, or rendered pixels.

For an invocation, add `--depth` to enable pixel depth export and disable
the default color target. Supply `--user FILE` for one module to initialize
its 32 user words from exactly 128 little-endian bytes. Use the stage's
user register base above. This controls descriptor specialization during
compilation. Keep the resulting module, push block and runtime data together.
These flags combine with `--position-xy`. Use only trusted local data.

Use `--position-xyz` when the fragment inputs include position Z. This
sets the input address mask to 0x702. For indirect descriptor specialization,
add one or more `--region HEX FILE` arguments after `--user FILE`. HEX is a
guest base address in hexadecimal, with an optional 0x prefix. Each file is
a nonempty, disjoint contiguous region of at most 16 MiB. The compiler sees
these bytes through GuestContext.memory for one invocation. Recompile when
descriptor layout or specialization inputs change. Missing descriptors can
specialize to constant-return helpers even in structurally valid modules.

[Physical read lowering](metal/physical-reads.md) describes supplying the
corresponding runtime resources and verifying fault flags on Metal.

For a logical 64-lane wave dispatch, `--invocation --subgroup64` sets the
compiler target subgroup size to 64 so that saved EXEC includes both halves
of the ballot. Use it with a backend that reconstructs a full logical wave.
The default target uses 32 lanes. `--wave32` instead selects a 32-lane guest
profile and cannot be combined with `--subgroup64`.
