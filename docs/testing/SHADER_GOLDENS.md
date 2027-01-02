# Animal Well shader goldens

Use the [focused commands](../../TESTING.md#golden-shader-regression-tests)
after changing the RDNA decoder, IR translator, descriptor mapping or
Metal output. The tests use the standalone
[shader analyzer](../../tools/analyze_shaders.md) and run without starting
the emulator.

## What is covered

The [manifest](../../tests/gpu/golden/aw.csv) contains one row for each
distinct program found in the active executable of Animal Well 01.000.011.
The [runner](../../tests/gpu/golden/check.py) reads the local game through
the existing content reader. It identifies allocations by stage and full
SHA-256 digest. The 108 registrations include six duplicates. Identity
and registration counts must match before translation starts.

| Stage | Wave32 and wave64 IR | Direct Metal and readback | Exact direct rejections |
| --- | ---: | ---: | ---: |
| Pixel | 59 | 34 | 25 |
| Primitive | 2 | 1 | 1 |
| Compute | 41 | — | — |
| **Total** | **102** | **35** | **26** |

The inventory covers recognized embedded programs in this executable.
Runtime-generated shaders and other versions can differ. The offline
translator has no direct compute backend. The 41 compute rows verify IR
generation only. No compute dispatch or output buffer is verified.

## Read the three results

- **`gpu.golden.aw.manifest`** runs without game files. It checks the
  complete inventory, the manifest schema and coverage counts. It
  independently derives expected colors for eight controls, including a
  volume sample, signed and unsigned exports, a masked write and vertex
  interpolation. It also checks that changing one expected result fails.
- **`gpu.golden.aw.translation`** decodes the actual local programs,
  checks instruction counts and compares SHA-256 digests of the pinned
  frontend's `ProgramToString` output at both wave widths. The frontend uses
  the analyzer's default stage inputs. A successful direct translation
  also checks the Metal source digest and a
  [separate digest of the bindings](../../tests/gpu/golden/golden.hpp).
  This catches changed descriptor roots even when the source is identical.
  For a rejected graphics program, the first rejection must match exactly.
  A different rejection or newly successful translation requires review.
- **`gpu.golden.aw.metal`** repeats translation and compiles the fresh
  output on a Metal device. The [renderer](../../tests/gpu/golden/render.mm)
  draws each accepted program into a 2×2 target and compares all 16 readback
  bytes in row order. Pixel stages receive a covering triangle, fixed scalar
  data and distinct texture bytes. The primitive stage receives vertex
  buffers and a fragment function that records the interpolated attributes.
  A mismatch reports the shader digest prefix, pixel, channel and values.

The output bytes are regression references for these controlled inputs.
A matching row does not verify the original game's draw state or confirm
correct presentation. See [GPU replay](GPU_REPLAY.md) and
[Metal diagnostics](METAL.md) for those checks. A known rejection records
where translation stopped. It cannot establish rendering support.

## Review a change

For detailed output, run the focused tests with `ctest -V`. Locate the
reported digest prefix in `aw.csv`. Check the first affected stage and
review the changed operations before updating a reference. A change in
formatting alone can affect an IR or source digest. For a newly accepted
program, verify the input layout and the resulting pixels on a Mac.

To produce a separate candidate for review, first rebuild the probe with
testing enabled. From the repository root, choose a **new** file in the
ignored build directory.

```sh
python3 -B tests/gpu/golden/check.py --probe build-shaders/shader_probe \
  --image "$AW" --candidate build-shaders/aw-candidate.csv
diff -u tests/gpu/golden/aw.csv build-shaders/aw-candidate.csv
```

The candidate command requires Metal for every direct success and refuses
to overwrite an existing file. Normal tests never rewrite the baseline.
Review each changed row and update the coverage counts and independent
controls when the supported set changes. Rerun all three checks with the
same image. Keep game binaries, translated source, private captures and
logs outside Git. Only the manifest and test code belong in the repository.

## Verified graphics draws

After the [standalone build](../../TESTING.md#golden-shader-regression-tests), run

```sh
AW="$AW" ctest --test-dir build-shaders --no-tests=error -V \
  -R '^gpu[.]golden[.]aw[.]graphics$'
```

The [fixture](../../tests/gpu/golden/graphics.py) pairs the accepted
primitive and constant pixel programs from the local image. Its register
writes, relocated headers, descriptors and data are generated in memory.
This establishes a controlled draw. It makes no claim about a matching
game submission, presentation or additional isolated shader coverage.

The [loader](../../tools/shader_analysis/pixel_draws.hpp) admits a single
zero-based triangle after direct register writes. It checks the draw word,
both complete program digests and entries, and the pixel wave width.
The [host pass](../../tests/gpu/golden/draw.hpp) translates the primitive,
links its varying masks to the pixel request and resolves scalar, indexed
and sampled ranges against the same snapshots. The Metal pass repeats
validation before encoding. The target is a private 2×2 RGBA8 texture.
Four pixel centers lie inside the triangle. The red, green and alpha
inputs are 1/4, 1/2 and 1/8. Blue retains the clear value because the
target mask disables it. Rounding to UNORM8 gives (64, 128, 255, 32)
at each center.

A missing image setting skips the case. Missing or conflicting context,
translation rejection, binding failure and Metal errors fail separately.
A missing device skips after host validation. A mismatch identifies the
pixel and channel. The test changes the binding, stage association,
entry, width, draw word and one expected byte independently. A separate
primitive control requires the POS1 translation rejection at byte 100
when the consumer is unverified.

### Adding a graphics case

Add a factory beside `masked_constant(programs)` and include its result
in `expectations` in `verify`. Look up both allocations by stage and full
manifest digest. Supply a frozen `DrawCase` with a unique fixture name,
both digests, draw word, pixel width, PS5S bytes, 16 independently derived
expected bytes, the primitive and pixel entry pair, and the stage under
test (default `pixel`). Identical keys must agree on the full case.
Coverage counts distinct stage and digest pairs across fixtures.

Use `case.run(probe, False)` for host validation and `case.run(probe, True)`
for synchronous readback. Preserve the original evidence for cases that
depend on a recorded draw. A width-only observation cannot establish
resource ownership. Extend the validator and renderer for other packet
shapes or targets before claiming coverage. Keep captures, binaries and
generated submissions local.
