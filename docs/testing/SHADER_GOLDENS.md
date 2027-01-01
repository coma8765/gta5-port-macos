# Golden pixel shaders

Use the [build and test commands](../../TESTING.md#golden-shader-regression-tests)
to check a translator change without a game launch. These tests belong to
the standalone [shader analyzer](../../tools/analyze_shaders.md). The main
emulator build has a separate CTest suite.

## What the Animal Well example checks

The [light mask fixture](../../tests/gpu/golden/aw_light_mask) is an
original, generated example of a lighting operation. It covers a failure
that a compilation check alone can miss. A shader can compile and render
black when it reads the wrong texture or channel. An intentionally unlit
pixel must also stay black.

The [RDNA program](../../tests/gpu/golden/aw_light_mask/pixel.words)
interpolates UV coordinates, samples a color texture and a light mask at
level zero, waits for both samples and exports one RGBA color. Slot 0
uses the image descriptor at `s0`, slot 1 uses `s8` and both samplers use
`s16`. The mask's red channel scales RGB. Alpha comes from the color
texture even in darkness.

The [input and expected bytes](../../tests/gpu/golden/aw_light_mask/case.json)
are in row order from the top left. Each RGB component is the color byte
times the mask's red byte divided by 255. These choices give whole numbers
so a one-byte error fails. The other mask channels have distinct values
to expose accidental swizzles.

| Pixel (x, y) | Color RGBA | Mask red | Expected RGBA |
| --- | --- | ---: | --- |
| (0, 0) | 210, 60, 15, 201 | 255 | 210, 60, 15, 201 |
| (1, 0) | 18, 207, 90, 153 | 85 | 6, 69, 30, 153 |
| (0, 1) | 60, 90, 240, 87 | 170 | 40, 60, 160, 87 |
| (1, 1) | 81, 150, 219, 33 | 0 | 0, 0, 0, 33 |

## Interpret a result

- **Translation** packs the hex words as little-endian DWORDs in a temporary
  directory. The [runner](../../tests/gpu/golden/check.py) requires a
  successful decode, nonempty IR for waves 32 and 64, and successful direct
  Metal translation. It checks the guest descriptor roots in Metal slot order,
  the full RGBA write mask and the [expected Metal source](../../tests/gpu/golden/aw_light_mask/expected.metal).
  A source difference produces a unified diff. Only line endings are normalized.
- **Metal** translates the words again and compiles that fresh source on
  the Mac. The [offscreen renderer](../../tests/gpu/golden/render.mm) draws a
  full-screen triangle into a 2×2 RGBA8Unorm target with nearest filtering
  and edge clamping. The runner compares all 16 bytes and reports the first
  differing coordinate, channel and values. Replacing the source golden cannot
  change the pixels it checks. A missing device returns 77 and CTest marks a
  skip. Compilation, pipeline, command or pixel failures fail the test.

These checks cover the generated operation with explicit inputs. To verify a
particular game draw, follow [GPU replay](GPU_REPLAY.md) and
[Metal diagnostics](METAL.md) separately. Keep game shaders, captures,
compiled libraries and logs private.

## Review a change

After rebuilding, inspect the diagnostic before updating any expectation.
To save a candidate outside the fixture, run from the repository root.

```sh
fixture=tests/gpu/golden/aw_light_mask
python3 -B tests/gpu/golden/check.py "$fixture" --probe build-shaders/shader_probe \
  --print-source > build-shaders/candidate.metal
diff -u "$fixture/expected.metal" build-shaders/candidate.metal
```

A difference gives `diff` exit code 1. Trace it back to the instructions,
slots, channels and export. For an intentional change, review the candidate
and the independent pixel calculation before editing the checked-in files.
The runner never rewrites them. Rerun both tests and include their results
with the diff. To check the entire analyzer, run
`ctest --test-dir build-shaders --parallel 3 --no-tests=error --output-on-failure`.

## Add a fixture

1. Create a directory under `tests/gpu/golden` with an original
   `pixel.words`. Use hexadecimal words separated by whitespace and
   `#` for instruction comments.
2. In `case.json`, list `bindings` in Metal slot order. Give each its
   `image_sgpr`, `sampler_sgpr` and four `rgba` pixels. Derive
   `expected_rgba` independently of the translator. The renderer supports
   1–16 directly bound 2D textures, UVs at `locn0`, no user buffer and
   one full RGBA output. Extend the runner first for other interfaces.
3. Use `--print-source` with the new path. Review and save the result as
   `expected.metal`. Add `add_pixel_golden(directory_name)` beside the
   existing case in the [analyzer CMake file](../../tools/shader_analysis/CMakeLists.txt).
4. Rebuild, list the tests with `ctest --test-dir build-shaders -N -R '^gpu[.]golden[.]'`
   and run the golden tests. In a temporary copy, change one expected
   byte and confirm the Metal test identifies that coordinate and channel.
