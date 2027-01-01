# Pretrained ARM64 programs

Use this workflow when you already have a trusted execution trace and
matching profile for an authorized image. The [offline generator](../../tools/arm_native.py)
ranks guest blocks and uses observed transitions to select graphs. CMake
links the generated program into the worker before you open the picker.

For a new source, use [static compilation](STATIC_COMPILATION_ARCHITECTURE.md).
It discovers code without training data. Reusing a signed worker or a Metal
shader cache saves preparation work. Neither cache trains a program.
[Clang profile-guided optimization](../../src/cpu/train.cmake) optimizes
the CPU adapter using synthetic controls.

If the profile came from an earlier N0 recording, keep a separate
[coverage sample](../benchmarking/CPU.md#measure-instruction-coverage-offline)
for evaluation. The live launcher rejects N0 collection. Never mix sites
and recorded visits from different builds.

## Generate one header per image

Use the [Release prerequisites and Python environment](../../README.md#build-and-test).
Keep inputs, generated headers, binaries and logs private. Set `PRIVATE`
to an existing, private directory outside the checkout. Use absolute paths.
Only build headers you trust. The compiler treats them as C++ source.

| Variable | Input from the same image and address layout |
| --- | --- |
| `REDUCED` | Directory containing the ranked block profile `blocks.jsonl` |
| `SITES` | Full [site inventory](../../tools/native_warm.py#L225-L254) (`n0-sites.tsv`) corresponding to that profile |
| `RX_BASE`, `RX_TEXT` | Loaded base and file containing the exact executable range, up to [256 MiB](../../src/cpu/native_program.hpp). Exclude page padding and synthetic service code. |
| `TRAIN_TRACE` | [Block entry addresses](../../tools/native_region.py#L62-L72) as little-endian 64-bit values, up to 128 MiB |

From the repository root, choose an unused output name. The example limits
the ranked profile to 16,000 rows. The generator also considers startup
sites and checks the inventory against the executable bytes.

```sh
umask 077
python3 -B tools/arm_native.py --arm-runtime --profile "$REDUCED" --blocks 16000 \
  --warm-sites "$SITES" --include-startup --warm-fallback-only \
  --startup-text "$RX_BASE" "$RX_TEXT" --graph-trace "$TRAIN_TRACE" \
  --output "$PRIVATE/program.hpp"
```

Regenerate headers when changing operand decoding or graph lowering.
Recompiling old generated C++ cannot recover a dropped source operand.
For example, an older `VANDNPS` lowering could use the destination as its
first source. Verify [scalar forwarding](CPU_RUNTIME.md#forwarding-scalar-xmm-values)
with the regenerated program.

## Link and launch

Use a fresh build directory. The example reuses the wheel and source
archive from the recommended build. Keep checked FEXCore, checked Unicorn
and service resume enabled for the [native runtime](../../src/cpu/unicorn.cpp#L3745-L3765).

```sh
BUILD="$PRIVATE/build-single"
cmake -S . -B "$BUILD" -G "Unix Makefiles" \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DPS5_CPU=ON \
  -DPython3_EXECUTABLE="$(command -v python3)" \
  -DUNICORN_ROOT="$PWD/build/deps/unicorn" \
  -DPS5_UNICORN_ARCHIVE="$PWD/build/deps/unicorn-2.1.4.tar.gz" \
  -DPS5_FEXCORE=ON -DPS5_FEX_CHECKED_IR=ON -DPS5_CPU_AUTO_PGO=OFF \
  -DPS5_ARM_STATIC_LAUNCH=OFF -DPS5_ARM_SERVICE_RESUME=ON \
  -DPS5_ARM_FIXED_PAGES=ON -DPS5_ARM_NATIVE_HEADER="$PRIVATE/program.hpp"
cmake --build "$BUILD" --parallel 4 --target ps5_live ps5_ui
```

For a [registry](../../src/cpu/native_programs.cmake), generate a second
header for a different image. Change `BUILD` to `"$PRIVATE/build-registry"`
and **replace the final CMake option line** with the following line.
The [registry configuration](../../src/cpu/targets.cmake#L287-L298)
excludes both the single header and fixed pages.

```text
-DPS5_ARM_FIXED_PAGES=OFF "-DPS5_ARM_NATIVE_HEADERS=$PRIVATE/program.hpp;$PRIVATE/second.hpp"
```

Leave static selection and legacy CPU overrides unset for both launch
methods. For the picker, run `"$BUILD/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui"`
and choose **Automatic → Launch**. For headless execution set `SOURCE`
to the matching package or folder.

```sh
unset PS5_EXPERIMENT_ARM_STATIC PS5_EXPERIMENT_ARM_COLD PS5_FEX_CHECKED_PLAN
"$BUILD/ps5_live" "$SOURCE" --auto
```

## Check the result

- Run `python3 -B tests/cpu/test_native_startup.py` and
  `python3 -B tests/cpu/test_native_warm.py` to check generation with
  synthetic inputs. These tests do not run your linked program.
- Each registry entry must support native execution. The
  [dispatcher](../../src/cpu/arm_native.cpp#L943-L981) accepts one matching
  immutable image, including bytes in uncompiled gaps. A mismatch or
  ambiguous match fails admission. For a registry, test A → B → A in
  fresh sessions and check the [registry controls](../../tests/cpu/native_programs.cpp).
- Look for `CPU_BACKEND native-arm64` and `ARM_STATIC_OWNER admitted=1`.
  Both static and pretrained builds can report these. Record how the
  header was generated. Confirm positive `native_charges` in
  [`ARM_CHECKED_SUMMARY`](STATIC_COMPILATION_ARCHITECTURE.md#trace-a-generated-guest-twice)
  at worker shutdown when detailed timing is enabled. Missing counters
  leave execution unverified. Check presentation and input separately.

## Test registry selection without private inputs

Use a fresh fixture build with the same dependencies as in [Link and launch](#link-and-launch).
The [registry test](../../src/cpu/targets.cmake#L572-L588) is registered
only with `PS5_ARM_NATIVE_FIXTURE=ON`. Omit both private header options.
With the recommended build's Python environment active, run the following
from the repository root. If reusing a compatible FEXCore prefix, add
`-DFEX_ROOT=/absolute/path/to/prefix` at configure time.

```sh
cmake -S . -B build-fixture -G "Unix Makefiles" \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DPS5_CPU=ON \
  -DPython3_EXECUTABLE="$(command -v python3)" \
  -DUNICORN_ROOT="$PWD/build/deps/unicorn" \
  -DPS5_UNICORN_ARCHIVE="$PWD/build/deps/unicorn-2.1.4.tar.gz" \
  -DPS5_FEXCORE=ON -DPS5_FEX_CHECKED_IR=ON -DPS5_CPU_AUTO_PGO=OFF \
  -DPS5_ARM_STATIC_LAUNCH=OFF -DPS5_ARM_SERVICE_RESUME=ON \
  -DPS5_ARM_FIXED_PAGES=OFF -DPS5_ARM_NATIVE_FIXTURE=ON
cmake --build build-fixture --parallel 4 --target native_programs_test
ctest --test-dir build-fixture --output-on-failure --no-tests=error \
  -R '^cpu[.]native_programs$'
```

Expect one test. It executes generated entries, checks selection when
images share an address and rejects ambiguous matches. A private registry
still needs a fresh launch for each selected image.
