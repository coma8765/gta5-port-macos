# Checked physical reads on Metal

Use trusted AnyPS5 registration vertex modules and the pinned SPIR-V
toolchain. Keep source binaries, regions, modules and payloads private.
Start with an empty output directory for each transformation.

```sh
mkdir "$PRIVATE/invoke" "$PRIVATE/logical"
"$ARCHIVE_SPIRV" --invocation --subgroup64 --user "$PRIVATE/user" \
    --region 2000000 "$PRIVATE/descriptors" --region 4000000 "$PRIVATE/attributes" \
    "$PRIVATE/invoke" "$PRIVATE/primitive-example.bin"
python3 tools/anyps5/metal/physical_reads.py --tools "$SPIRV_TOOLS_BIN" \
    "$PRIVATE/logical" "$PRIVATE/invoke/primitive-example.spv"
v="$PRIVATE/logical/primitive-example.spv"
"$METAL_BUILD/wave_dispatch" "$v"
"$METAL_BUILD/wave_dispatch" "$v" "$PRIVATE/resources" > "$PRIVATE/vertices"
```

The two example region addresses must agree with the supplied user SGPRs.
Use the layout printed by the chosen pipeline. Kernel and raster bindings
can differ. Supply `vertex.buffer.N` for each ordinary buffer, heap and
pages slot, using the final Metal index N. The CLI supplies the fault
slot and the size table. The paired push block stays beside the module.
The flattened SRT slot contains the actual words selected by the compiler,
including attribute selectors. Inspect the invocation for the expected
order. Direct storage buffers remain independent of the heap.

## ABI

The converter validates the input and output for Vulkan 1.1. It preserves
the compiler's guest lookup, probe, span and byte fallback logic. Each
physical pointer conversion must feed an immediate aligned 32-bit read or
an unsigned byte read widened to 32 bits. They become bounded logical word
reads from a read-only storage buffer. Byte reads use little-endian lane
selection. Arbitrary physical writes and pointer arithmetic on converted
pointers are unsupported.

* Binding 59 holds AnyPS5's page table. Its four little-endian u32 header
  words are 1, range count, 32, 0. Each sorted disjoint range consists of
  three u64 fields (guest start, exclusive guest end, heap byte offset),
  then two u32 fields (read permission 1, reserved 0). Use byte offsets
  from the start of the shared heap. No host GPU addresses enter the table.
* Binding 63 is the shared heap. Reserve its first four bytes. The heap
  must contain each complete mapped interval. Invalid reads select the
  reserved word and atomically flag the draw. Both the table and heap
  must remain immutable for the whole command.
* Binding 60 is a dedicated, zero-initialized 36-byte shared fault buffer.
  Only the aggregate atomic flag at word 7 is consumed. Secondary compiler
  diagnostic stores are removed to avoid competing writes between lanes.
* Binding 61 is the flattened SRT. Reflection checks constant offsets when
  the compiler did not emit an array length query.

The API uses Plan.pages, Plan.heap and Plan.fault for final Metal indices.
Bind full shared buffers at zero offset and run validate before encoding.
After successful command completion call check_faults(plan, bindings)
before using output. A nonzero flag invalidates every result of that
submission. Keep fault storage separate from all resources across stages.

## Offline checks

The generated test exercises both byte and word loads, an invalid table
range and a misaligned physical word. Archive checks use supplied uniform
buffers with floating-point values, mapped V# descriptor tables and actual
64-lane vertex dispatch. Compare position and parameter exports with the
decoded RDNA arithmetic. Ignore padding and internal clip-distance fields
when checking original exports. A completed draw with only clear pixels
does not establish correctness. These probes do not recover game state.

## Reference procedure

For the 73 physical archive records, the compiler received a generated
descriptor region starting at guest 0x2000000 and an all-zero attribute
table at 0x4000000. The vertex user base was s8. The indirect load's
source SGPR pair pointed to the descriptor region, followed by the
attribute table pointer. Each descriptor contained four u32 words
`0x3000000, 0x100000, 4096, 0x4dfac`. Runtime heap bytes were four
reserved bytes then 32 descriptors. The single page table interval
was [0x2000000, 0x2000200) at heap byte offset 4. The mapped table
and compiler specialization input must agree.

For 70 straight-line records, use constant FP32 1 and 2 in separate
passes for data buffers, with zero attribute selectors and zero texture
inputs. The reference used gfx1010 instruction disassembly, decoding
omitted SDWA moves from the original words. Evaluate vertex v5 as the
vertex index and v8 as instance zero. Constant loads eliminate address
variation within the supplied ranges. Evaluate ALU in program order,
rounding to FP32 after each instruction and after the product for
non-fused MAD and MAC. Check all four components of each POS0 and PARAM
export at its reflected offset for every lane, excluding alignment bytes.

Three additional checks use the following independently reduced formulas
from the decoded instruction streams. These are validation probes only.
The translation and execution code never consults record identities.

* For 60601, with x equal to 1 or 2, the unsigned instance division has
  zero quotient and remainder. Let u be the unsigned bit pattern of x
  converted numerically to FP32. Position X and Y evaluate to u after
  rounding, since even the largest added term x times (x + (lane >> 2))
  is smaller than half a step at u. Z is zero and W is one.
* For 2848432, x equal to 0.25 or 0.5 takes the scalar comparison's
  lower branch. Both position and PARAM0 have four components equal to
  x + 3x(x² + x). The opposite branch remains untested.
* For 3989078, compile with `--subgroup64` to preserve both halves of
  saved EXEC. Index input zero selects the first register pair in every
  lane. With scalar buffers set to x equal to 1 or 2, all position
  components equal x + 2x². This checks a uniform gather index only.

All checks compare generated inputs. Uniform values cannot distinguish
permuted slots or addresses with identical contents. They do not prove
equivalence for all inputs or establish the actual game bindings.

## Additional fixture options

For ordinary 2D RGBA textures the optional file `fragment.texture.N.size`
(or `vertex.texture.N.size`) holds two little-endian u32 dimensions, width
then height. Each is in [1,4096]. The input may occupy up to 64 MiB.
Without the sidecar the default remains 8 by 8. For a uniform reference
run pass matching bounds with `--image-size WIDTH HEIGHT`. The render
target remains 8 by 8. This supports integer lookup tables wider than the
target. Other texture shapes retain their existing layouts.

The fragment reference option `--typed-f32 1` or `--typed-f32 4` requires
a tightly packed 16 KiB buffer of FLOAT or FLOAT4 records with matching
stride, full record count and zero offset. Out-of-range records read
zero. This is an explicit binding assumption. Supply matching V# words
when compiling the invocation.

For uniform reference disassembly, give the known byte offset of the
terminal S_ENDPGM instruction. The helper rejects unexplained gaps and
recovers the full-word VOP1 SDWA move with absolute value or negation
when LLVM reports both dwords as invalid.

```sh
python3 tools/anyps5/metal/reference_disassembly.py "$PRIVATE/program.bin" \
    --bytes "$ENDPGM_OFFSET" --llvm "$LLVM_MC" > "$PRIVATE/program.asm"
```
