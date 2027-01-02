# Testing

Start with the [testing guide](docs/testing/README.md) for the emulator
build, CPU checks, runtime validation and GPU replay.

## Golden shader regression tests

The [shader goldens](docs/testing/SHADER_GOLDENS.md) exercise
**RDNA → SPIR-V → MSL → Metal** with recorded draw state. They cover
34 distinct shader programs. Of these, 29 run in offscreen Metal replays
and five more reach library compilation and linking. A game launch and
CPU prebuild are unnecessary.

Run the public manifest and comparison tests from the repository root.
The Analysis workflow runs this same command without private captures.

```sh
python3 -B tests/gpu/golden/test_manifest.py
```

For the real captures on macOS, set `SHADER_CAPTURES` to the
[private request directory](docs/testing/SHADER_GOLDENS.md#private-inputs)
and `TOOL_ROOT` to the [shared shader tools](docs/user_interface/SHADERS.md#shared-shader-tools).
Use absolute paths. Build the replay target from the top-level project.

```sh
cmake -S . -B build-goldens -DCMAKE_BUILD_TYPE=Release \
  -DPS5_CPU=OFF -DBUILD_TESTING=ON -DPS5_WINDOW_SHADER_TOOLS="${TOOL_ROOT:?}"
cmake --build build-goldens --parallel 3 --target gpu_observed_metal
SHADER_CAPTURES="${SHADER_CAPTURES:?}" ctest --test-dir build-goldens -V \
  --no-tests=error -R '^gpu[.]golden[.]'
```

To focus on one program, [select its shader file](docs/testing/SHADER_GOLDENS.md#testing-one-shader).
New [shader and capture files](docs/testing/SHADER_GOLDENS.md#adding-a-shader) are discovered automatically.

Expect three tests on macOS. The manifest runs on any host. Missing
capture configuration skips the two private tests. A missing Metal device
skips execution. Check the skipped list before claiming GPU coverage.
