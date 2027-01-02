# Testing

Start with the [testing guide](docs/testing/README.md) for the emulator
build, CPU checks, runtime validation and GPU replay.

## Golden shader regression tests

Animal Well 01.000.011 has **102 unique embedded shader programs** in the
current inventory. The [golden suite](docs/testing/SHADER_GOLDENS.md)
compares all 102 translations and renders 35 graphics programs offscreen.
No game launch or CPU prebuild is needed.

From the repository root, verify the manifest and comparison logic without
game files. This also runs in the Analysis workflow.

```sh
python3 -B tests/gpu/golden/test_manifest.py
```

For the actual shader tests, set `AW` to your local 01.000.011 `.ffpfsc`
image or its active `eboot.bin`. Set `ANYPS5_ROOT` to a local checkout of
[AnyPS5 at the pinned revision](https://github.com/boykopovar/AnyPS5/tree/7251c7a862859da6026950850db2287ae027ba14).
Use macOS with Xcode, a C++23 compiler, CMake 3.22+, Python 3.9+ and zlib.

```sh
cmake -S tools/shader_analysis -B build-shaders -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=ON -DANYPS5_ROOT="$ANYPS5_ROOT"
cmake --build build-shaders --parallel 3 --target shader_probe
AW="$AW" ctest --test-dir build-shaders --no-tests=error --output-on-failure \
  -R '^gpu[.]golden[.]aw[.]'
```

Expect the manifest, translation and Metal checks on macOS. Without an
`AW` environment variable, image-dependent tests skip. An invalid
path or a different inventory fails. A missing Metal device skips GPU
execution. Check the skipped list before reporting coverage.

### Verified graphics draws

With the same probe and image, run the [paired graphics control](docs/testing/SHADER_GOLDENS.md#verified-graphics-draws) alone.

```sh
AW="$AW" ctest --test-dir build-shaders --no-tests=error -V \
  -R '^gpu[.]golden[.]aw[.]graphics$'
```

This test validates a generated draw, binds both real stages and checks
the 2×2 Metal readback. Missing image configuration or a missing device
skips execution. A failed context check, translation, binding or byte
comparison fails the test. Count this result separately from the 35
isolated readbacks.
