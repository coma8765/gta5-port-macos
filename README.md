# PS5 platform experiments for macOS

Step 1 of the [platform plan](docs/plan/ps5-macos-platform/PLAN.md) measures CPU candidates, checks an offline graphics submission and inspects startup dependencies. Only original synthetic programs execute. The inspection tool has no path to a CPU worker.

## Build and test

Use an Apple silicon Mac with Rosetta, Xcode 26.5 (Apple Clang 21.0.0 build 2100.1.1.101), CMake 3.22 or newer and native Python 3.9 or newer. The guest assembler targets freestanding x86-64 ELF. The build uses LLD, llvm-readobj and llvm-objcopy from Android NDK 23.1.7779620 (LLVM 12.0.8). Install that side-by-side NDK through Android Studio or point `-DFIXTURE_LLVM=/path/to/bin` at its host tools. No Android runtime or target libraries are linked.

```sh
python3 -m pip install --target build/deps unicorn==2.1.4
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

With the prerequisites installed, the default suite needs no network, game files or public captures. For an existing wheel installation set `-DUNICORN_ROOT=/path/to/site-packages/unicorn`. Use `-DPS5_CPU=OFF` for static inspection and GPU tests alone. A missing Unicorn package omits its tests. Check the configure output and CTest test list before interpreting a run.

## Reproduce the experiments

* **Fixtures** — `ctest --test-dir build -R fixture_digests -V` rebuilds in a fresh directory, checks ELF properties with llvm-readobj and compares every generated payload and manifest by SHA-256. See `build/fixtures/hashes.json`.
* **Synthetic startup** — `ctest --test-dir build -R synthetic_startup -V` applies the C++ probe's segment plans and initial stack to fresh Unicorn instances in A → B → A order. A adds two integers. B uses a different load bias, a test wrapper, an initialized TLS word and a relocated pointer. INT3 marks a simulated import. B calls the resolved `fixture_error` export in `libfixture.so` and records the return value in the caller. The negative case replaces the export while leaving `service.bin` unchanged. Expected calls and register values are in [expected.json](tools/fixtures/expected.json). Test identifiers and the stack convention make no claim about the PS5 ABI.
* **CPU comparison** — See [CPU experiment](experiments/cpu/README.md) for the full measurements. CTest covers smoke checks, TLS base switching and timeout reporting.
* **Public graphics capture** — `cmake --build build --target gpu_capture` fetches and verifies the optional pinned public input. See [C1 evidence](experiments/gpu/README.md) for the register and shader checks.
* **Read-only startup inspection** — `build/ps5_startup build/fixtures/B` prints the inventory. To check the specific image from the plan, configure with `cmake -S . -B build -DPS5_PRIVATE_IMAGE="$SOURCE"` using its absolute path, then run `ctest --test-dir build -R private_inventory -V`. Clear the cached path with `cmake -S . -B build -UPS5_PRIVATE_IMAGE`. The opt-in check verifies the image digest before and after inspection. A passing regression means the expected inventory and blocker were observed.

The image subset accepts a contiguous PFS extent, stored or zlib PFSC blocks and initialized, contiguous exFAT root files with ASCII names spanning one or more filename records. Dependency lookup uses exact sibling names only. Missing files in that search scope may exist elsewhere in an application. The `relocation_blocker` field identifies the first module and unsupported relocation type encountered in the dependency walk. The loader supports a limited set of readable records, with no decryption or execution of private modules.

[Experiment results](docs/plan/ps5-macos-platform/result.schema.json) distinguish an observed failure from a blocked test. Keep build products, local reports and captures out of Git and published artifacts.

## Step 1 decision on this Mac

The clean Release suite passed ten default checks and the optional image regression. The [full CPU experiment](experiments/cpu/README.md) goes beyond those checks. The run with the revised TLS probe reproduced the failures.

| Candidate | Worst batch p95 in the integrated run | Decision |
| --- | ---: | --- |
| Unicorn 2.1.4 on arm64 | 1.734 ms | Keep for single-thread diagnostics. Two engines sharing memory lost locked increments. |
| Rosetta mapped worker | 0.169 ms | Synthetic only. The FS-base probe raised SIGILL, the requested JIT address differed, and host access remains unrestricted. |

Both workers completed 20 cold launches and 100 cancellations within the cancellation budget. Neither qualifies for real input. Evaluate a CPU backend with coherent shared atomics before attempting live startup. These timings cover the fixed synthetic tick only.

A → B → A reached service exits with EAX values 42, 13 and 42. B's stub returned −22. The public C1 check verified 18 packets and rejected both missing state and truncation. The read-only private check found the five expected loadable segments and 17 direct dependencies. The first unresolved root-level name was `libSceAgcDriver.prx`. No private code ran. No frame was rendered.
