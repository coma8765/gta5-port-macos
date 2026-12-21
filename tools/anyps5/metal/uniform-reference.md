# Checking constant-resource draws against decoded RDNA

Use this offline diagnostic with reviewed, trusted gfx1010 pixel programs.
The reference interprets LLVM instruction text on the CPU. It never reads
the translated SPIR-V or Metal shader. Use an independently established
code length in bytes up to, but excluding, the terminating S_ENDPGM.
Keep the binary, assembly and readback outside the repository.

```sh
python3 reference_disassembly.py "$binary" --bytes "$length" > "$tmp/body.s"
python3 uniform_reference.py "$tmp/body.s" "$tmp/planes" \
    --word 0.5 --rgba 128 64 192 255 --position 2 --clear-sentinel
```

The second command compares a readback made with the [draw bridge](execution.md).
For this example, generate an invocation with position XY enabled. Use the
same constant float4 attribute (all components 0.5) at each vertex, the same
RGBA8 texel on every slice of every image and a 16 KiB buffer of repeated
little-endian float32 words in each input buffer slot. Preserve the
compiler's push constants and data block. The color probe accepts
`--clear-sentinel` after any `--wave-quad BASE` argument. This clears every
MRT to (0.25, 0.5, 0.75, 1) so a transparent black export is distinguishable
from a discarded fragment. Omit the flag on both commands for transparent
clear. The verifier rejects an unchanged clear plane set, a wrong target
count, nonfinite exports and any byte difference including signed zero.

## Input variations

* Use `--buffer FILE` instead of `--word` for identical 16 KiB inputs with
  fields at selected byte offsets. For a bounded loop, `--count-offset N`
  models a little-endian integer 3 at byte N. Set this word in the actual
  resources before submission. Check every loop bound before launching.
* Use `--typed-f32 1` or `--typed-f32 4` only for the corresponding packed
  float V# layout and 4096 or 1024 records in the 16 KiB buffer.
* Use `--rgba-f32 R G B A` for RGBA32Float images. For example the bit
  pattern 0x3f003800 represents a finite float with half 0.5 in its low
  16 bits. A normalized byte texture cannot supply arbitrary packed bits.
* Use `--attr 0` for constant zero attributes. Position counts 0, 2 and 3
  select no position, pixel-center XY and pixel-center XYZ with Z zero.
  The standard triangle covers integer texels x + y < 7. Use
  `--full-coverage` for an oversized triangle with clip-space corners
  (-1, 1), (3, 1), (-1, -3) and W one. This avoids partial quads on the
  hypotenuse. Keep the 8 by 8 viewport and all other inputs unchanged.

## Scope

The interpreter models individual lanes and uniform resources. Descriptor
loads are opaque. Sampled textures are spatially constant, so these checks
cannot detect a wrong texel coordinate, descriptor permutation or filter.
The mask model represents a lane's membership as a boolean. It preserves
the identity of saved EXEC halves across lane spills. Full-mask numeric
operations and arbitrary divergent control flow require other references.
The checker compares transfer traces for position-dependent quad operations
and rejects nonuniform sources. Only use this model after establishing
the branch and active-lane assumptions for the chosen inputs.

The CPU uses binary32 rounding between instructions and half conversion
toward zero at packed exports. Host math functions supply transcendental
references. The checks establish agreement on individual fixtures only.
In particular, full quads can match while boundary quads differ. A zero
attribute probe can avoid a trigonometric dither difference seen with 0.5.
Keep both failures in reports when a different probe succeeds.
