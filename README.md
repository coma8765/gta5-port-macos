# PS5 compatibility on Apple silicon

The macOS launcher uses one **Automatic** path for every game. Select a
package or extracted folder. The loader resolves its modules and imports,
the runtime creates a fresh session, and Metal renders the work that the
guest submits. [Project status](docs/STATUS.md) records which results have
been demonstrated for each title.

Use **static ARM64 recompilation** for a new selection. The launcher prepares
a signed worker for the selected code before execution and can reuse it on
a later launch. A separate build can link
[pretrained ARM64 programs](docs/architecture/PRETRAINED.md) from trusted
generated headers. Both use the [same runtime](docs/architecture/README.md).

| Task | Guide |
| --- | --- |
| Find a guide or check compatibility | [Documentation](docs/README.md) and [project status](docs/STATUS.md) |
| Launch a game or try a generated scene | [macOS interface](docs/user_interface/README.md) and [shader tools](docs/user_interface/SHADERS.md) |
| Trace a selection from the picker to native execution | [Static compilation](docs/architecture/STATIC_COMPILATION_ARCHITECTURE.md) |
| Follow a GPU submission from guest memory to the screen | [GPU architecture](docs/architecture/GPU_RUNTIME.md) |
| Verify a change locally | [Testing](docs/testing/README.md) and [benchmarking](docs/benchmarking/README.md) |
| Plan and review a contribution | [Agent instructions](AGENTS.md) and [reporting guidance](docs/SECURITY.md) |

## Build and test

Use a native Apple silicon shell with Rosetta installed, Xcode 26.5,
CMake 3.22 or later and native Python 3.10 or later. The generated fixtures
use LLD, llvm-readobj and llvm-objcopy from Android NDK 23.1.7779620.
Install that side-by-side NDK under the default Android SDK or pass
`-DFIXTURE_LLVM=/absolute/path/to/bin` when configuring.

Start in the repository root with a fresh `build` directory. Keep the same
shell for the build, launcher and tests. If you reopen the shell, repeat
the two exports. Use the SDK from the selected Xcode installation.

```sh
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
mkdir -p build/deps
python3 -m pip install --target build/deps capstone==5.0.7 unicorn==2.1.4
export PYTHONPATH="$PWD/build/deps"
curl -fL https://codeload.github.com/unicorn-engine/unicorn/tar.gz/refs/tags/2.1.4 \
  -o build/deps/unicorn-2.1.4.tar.gz
cmake -S . -B build -G "Unix Makefiles" \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DPS5_CPU=ON \
  -DPython3_EXECUTABLE="$(command -v python3)" \
  -DPS5_FEXCORE=ON -DPS5_FEX_CHECKED_IR=ON \
  -DPS5_ARM_STATIC_LAUNCH=ON -DPS5_CPU_AUTO_PGO=OFF -DPS5_SSH_BENCH=OFF
cmake --build build --parallel 4 --target \
  ps5_live ps5_native_text scoped_validation_fixture ps5run ps5_ui
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^runtime[.](native_text|native_libraries|native_seeds)$'
```

These three tests check extraction and discovery with generated inputs.
Next, [verify the signed worker](docs/testing/README.md#check-a-generated-static-worker)
and [run a generated guest twice](docs/benchmarking/README.md#generated-startup-run).
For broader coverage, build all targets with `cmake --build build --parallel 4`.
Check the [test configurations](docs/testing/README.md#choose-a-ctest-run)
before running the suite. Some CPU controls need a separate fixture build.

### Why the build still includes FEXCore and Unicorn

Standalone FEXCore and Unicorn execution is deprecated. The admitted ARM64
dispatcher can still request checked fallback. The build also uses the
reference engines for test controls. The [static configuration](src/cpu/targets.cmake)
requires checked FEXCore and the checked Unicorn return interface.

The first configure builds [pinned FEXCore](src/cpu/fex_build.cmake) and
[checked Unicorn](experiments/cpu/optimized.cmake). For an existing compatible
FEXCore prefix from [the build script](experiments/fex/build.sh), add
`-DFEX_ROOT=/absolute/path/to/prefix`. The Python wheel supplies a separate
synthetic startup test. Keep the source archive for the checked library.

Static launch is opt-in. A plain Release build defaults to first-touch
compilation. Keep a [pretrained build](docs/architecture/PRETRAINED.md)
in a separate directory. Static discovery takes no training trace, and
automatic Clang profile training must stay off for the static build.

## Inspect and launch

Run the local picker directly so it inherits the Python environment.
Choose **Open… → Automatic → Launch**. Use only sources you are authorized
to run. Keep game files, generated workers, captures and private logs local.

```sh
PS5_EXPERIMENT_ARM_STATIC=1 PS5_ARM_LAUNCH_TIMING=1 \
  build/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui
```

**Prepare** checks startup without executing the guest. **Launch** sends
the selection to the static helper. A worker cache hit and a shader cache hit are independent.
Configure the [shared compiler](docs/user_interface/SHADERS.md#shared-shader-tools)
for draws that require new Metal shaders.

For a headless launch, set `SOURCE` to the selected package or directory.
The helper selects the matching signed worker and sets the static flag.

```sh
python3 -B tools/arm_prebuild.py --build-dir build --source "$SOURCE" --launch --auto
```

## Reproduce the experiments

### Static inspection and synthetic execution

Run `build/ps5run inspect build/fixtures/A --json` or
`build/ps5run check build/fixtures/B --json` to inspect a generated input.
A successful command can still report a blocked launch. Read the
[preflight report](docs/testing/INSPECTION.md) before diagnosing execution.

### Generated interactive desktop checks

On an active macOS 14 or newer desktop with Metal, run
`cmake --build build --target generated_interactive_desktop` by itself.
Keep the display awake and leave the probe windows undisturbed. The
[generated scene](apps/macos/README.md) checks input, presentation and
restart. Game compatibility requires a separate live run.

### Offline capture replay

Use [Open Capture…](docs/user_interface/README.md#replay-a-capture) to
inspect a recorded submission. To reproduce an entire stream, follow the
[GPU replay guide](docs/testing/GPU_REPLAY.md). For further analysis, see the
[GPU submission analyzer](tools/analyze_gpu_submission.md),
[shader analysis](tools/analyze_shaders.md) and [shader report](tools/shader_report.md).

### Diagnose a startup failure

Check the [import and service evidence](docs/testing/IMPORTS.md) to identify
the first operation the shared runtime cannot handle. Reproduce it with a
[generated guest](docs/testing/RUNTIME.md) and check the same behavior
after a fresh launch. Keep title-specific expectations in the test.

## macOS CI downloads

The [macOS workflow](.github/disabled-workflows/macos.yml) is paused, so CI
does not publish new CLI or GUI ZIPs. [Build locally](#build-and-test) or
use an existing download. Keep the extracted `ps5_ui.app` next to its
`runner` directory.
Static compilation needs the local build tree and toolchain. The
[packaged UI configuration](apps/macos/CMakeLists.txt) excludes static launch.
