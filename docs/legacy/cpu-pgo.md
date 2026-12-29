# Training the ARM64 CPU adapter on generated controls

Run from the checkout on Apple silicon with Xcode, CMake, Python 3.9+ and
the project's optimized Unicorn headers and static library.

```sh
python3 tools/cpu_pgo.py --unicorn-root /path/to/deps --rounds 7
```

Each run creates a fresh directory under `build-pgo` (override with
`--output`). Keep the source and dependencies unchanged throughout the run.
The tool uses Unix Makefiles, Release, ARM64 and two build jobs. The
`cpu_test` build ID pulls in runtime and GPU libraries. The only programs
run for training and validation are generated CPU controls.

1. Build with `PS5_CPU_PROFILE_GENERATE=ON`. Run `cpu_test`, `bmi_test`,
   `shifts_test`, `vector_blend_test` and `native_blocks_test --benchmark`.
   Each links the production adapter. A skip, timeout, missing raw profile
   or failed control stops the run.
2. Merge the five named raw profiles with Xcode's `llvm-profdata`.
   Check that the indexed profile contains executed `Unicorn::run` code.
   See `profile.txt` for the function count.
3. Build separate baseline and `PS5_CPU_PROFILE_USE` trees. Check the
   adapter's compilation flags and run the same correctness controls
   in both. CMake treats outdated profile diagnostics as errors.
4. Alternate which build runs first each round. The printed times are
   medians of per-process medians in nanoseconds. Negative changes mean
   lower latency. Inspect `samples.json` for the per-process values.

To apply the validated profile to a separate Release build of the same
source with the same toolchain and dependencies, use the absolute path
printed at completion. Keep that file available for incremental builds.

```sh
cmake -S . -B build-trained -DCMAKE_BUILD_TYPE=Release \
  -DUNICORN_ROOT=/path/to/deps -DPS5_CPU_PROFILE_GENERATE=OFF \
  -DPS5_CPU_PROFILE_USE=/absolute/path/to/cpu.profdata
cmake --build build-trained --parallel 2 --target ps5_cpu
```

Retrain after changing adapter code, build settings or compiler.
Only the adapter receives PGO. The prebuilt Unicorn library stays fixed.
The benchmark is also part of training, so its results measure the
trained operations. They cannot predict frame times or performance on
unseen instruction mixes. No default build settings change.
