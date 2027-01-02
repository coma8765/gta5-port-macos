# Testing

Use the same **Automatic** launch path for every game. For changes to
ARM64 recompilation, start with a generated application and check that its
signed worker runs code compiled before launch. Run the commands below from
the repository root. After setup, they need no network access or game files.

For shader translator changes, run the [golden shader tests](../../TESTING.md#golden-shader-regression-tests).
The [Animal Well suite](SHADER_GOLDENS.md) compiles 34 captured programs
through SPIR-V and MSL. It checks 29 of them in 284 offscreen Metal draws.
The manifest check runs without game files.

## Check a generated static worker

Follow the [Release build instructions](../../README.md#build-and-test).
Use a clean `build` with `PS5_ARM_STATIC_LAUNCH=ON`. CMake leaves this
option off by default. A first-touch build compiles on demand and omits
the static worker tests. Check the configuration and the registered names
before interpreting a result.

```sh
grep '^PS5_ARM_STATIC_LAUNCH:BOOL=ON$' build/CMakeCache.txt
cmake --build build --parallel 4 --target \
  ps5_live ps5run ps5_native_text scoped_validation_fixture
ctest --test-dir build -N -R '^runtime[.](native_seeds|static_worker|cold_preparation)$'
ctest --test-dir build --parallel 1 --no-tests=error --output-on-failure \
  -R '^runtime[.](native_seeds|static_worker|cold_preparation)$'
```

Expect three tests. Each answers a different question.

| Test | What it verifies |
| --- | --- |
| [`runtime.native_seeds`](../../tests/runtime/native_seeds.py) | The discovery pass identifies instruction starts from loader metadata. |
| [`runtime.static_worker`](../../tests/runtime/static_worker.py) | Switching A → B → A reuses the right worker and repeats the same service trace. A mismatched worker stops before execution. |
| [`runtime.cold_preparation`](../../tests/runtime/cold_preparation.py) | The helper compiles and signs a worker for a generated application and library on a cache miss. A second preparation reuses the worker. A busy benchmark lock causes a skip. |

For an end-to-end headless check of **Automatic**, run the
[generated startup example](../benchmarking/README.md#generated-startup-run).
Look for both admission and evidence of executed ARM64 instructions.
A cache hit confirms reuse. The generated test stops before rendering, so
gameplay and presentation need separate evidence.

Use the [import guide](IMPORTS.md) to check a service binding and the
[CPU checks](CPU.md) to isolate an execution difference. To reproduce a
failure, follow [Runtime validation and checkpoints](RUNTIME.md). To check
a captured submission or generate an offscreen image, use [GPU replay](GPU_REPLAY.md).
For incorrect pixels, [trace the draw in Metal](METAL.md).

Standalone FEXCore and Unicorn launch strategies are deprecated. The
[static build](../../src/cpu/targets.cmake) still requires checked FEXCore
and Unicorn for fallback. Keep those dependencies enabled. Independent
reference tests can help isolate a discrepancy, but they cannot establish
that a static worker ran.

## Quick checks without a build

Use Python 3.10 or newer for these checks. The static benchmark tests use
`zip(strict=True)` to detect mismatched records.

```sh
python3 -B tools/test_first_submission.py
python3 -B tools/test_cpu_bench.py
python3 -B .github/test_static_benchmark.py
python3 -B tests/macos/interactive_reports.py
```

These scripts check how the tools interpret generated timing and display
reports. To collect a measurement, follow the [benchmarking guide](../benchmarking/README.md).

## Choose a CTest run

For the checks below, finish the full Release build with `BUILD_TESTING=ON`.
The focused build above only prepares the static checks.

```sh
ctest --test-dir build -N
```

| Change | Filter for `ctest -R` | What it checks |
| --- | --- | --- |
| Fixtures and loading | `^(fixture_digests\|content\|loader)$` | Fixture consistency, content access and module loading |
| Launcher | `^macos[.](selection\|display_drain\|interactive[.]reports)$` | Source selection, pending display work during Stop and generated reports |

For example, this command fails if the launcher filter matches no tests.

```sh
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^macos[.](selection|display_drain|interactive[.]reports)$'
```

Omitting `-R` selects every registered test. Check which CPU configuration
each test expects. For example, the static build registers
`cpu.fex_fallback`, but the [float](../../tests/cpu/fex_float.cpp#L266-L268)
and [region](../../tests/cpu/fex_regions.cpp#L807-L809) controls request
standalone ahead-of-time FEX execution. The [static adapter](../../src/cpu/fexcore.cpp#L2000-L2008)
rejects that mode with `arm_native_requires_checked_jit`.

### Run the CPU reference controls

Configure the separate [generated fixture build](../architecture/PRETRAINED.md#test-registry-selection-without-private-inputs).
Use the same build directory for these two checks.

```sh
cmake --build build-fixture --parallel 4 --target \
  native_programs_test fex_float_test fex_regions_test
ctest --test-dir build-fixture --parallel 1 --no-tests=error --output-on-failure \
  -R '^cpu[.](native_programs|fex_fallback)$'
```

Expect both tests to pass. The first exercises program selection. The second
compares CPU results and checks counters using synthetic inputs. Keep this
build separate from game launches.

## Local parallel checks

After the build finishes, use one CTest process to schedule independent
checks. For example, these five tests can share up to four workers.

```sh
ctest --test-dir build --parallel 4 --no-tests=error --output-on-failure \
  -R '^(fixture_digests|content|loader|macos[.](selection|interactive[.]reports))$'
```

Check that all five names appear in the results. `--no-tests=error` catches
an empty selection but cannot detect one missing test. A single CTest
process respects `RUN_SERIAL` across its selection. Separate CTest processes
cannot coordinate those tests with one another.

Run the offscreen display check on a Mac with Metal access.

```sh
ctest --test-dir build --parallel 1 --no-tests=error --output-on-failure \
  -R '^macos[.]display_drain$'
```

Run [desktop checks](../../README.md#generated-interactive-desktop-checks),
the [serialized CPU experiment](../../tests/cpu/serialized.py) and
[timed benchmarks](../benchmarking/README.md) one at a time on an idle host.
Report the commit, build options, worker count, selected tests and any
missing coverage.

## Interpret the result

- **Missing** — Check the configuration and the names from `ctest -N`.
  Disabling `PS5_CPU` omits CPU coverage. An absent Unicorn Python package
  can leave out `synthetic_startup`.
- **Skipped** — Record the reason. For example, `macos.display_drain`
  returns 77 when it cannot find a Metal device. Check the skipped list
  even when CTest prints `100% tests passed`.
- **Failed** — Report the revision, build options, exact filter and first
  failing assertion. Follow the [reporting guidance](../SECURITY.md)
  when sharing results.
