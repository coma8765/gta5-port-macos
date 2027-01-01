# Testing

Start with the [testing guide](docs/testing/README.md) for the emulator
build, CPU checks, runtime validation and GPU replay.

## Golden shader regression tests

Run the generated Animal Well light mask example after changing pixel
translation, resource binding or color exports. It needs no game files.
Set `ANYPS5_ROOT` to a local checkout of
[AnyPS5 at the pinned revision](https://github.com/boykopovar/AnyPS5/tree/7251c7a862859da6026950850db2287ae027ba14).
Use a C++23 compiler, CMake 3.22+, Python 3.9+ and zlib. On macOS, install
the Xcode tools and run from a session with Metal access.

From the repository root, build the standalone shader analyzer and run
its golden tests.

```sh
cmake -S tools/shader_analysis -B build-shaders -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=ON -DANYPS5_ROOT="$ANYPS5_ROOT"
cmake --build build-shaders --parallel 3
ctest --test-dir build-shaders --no-tests=error --output-on-failure \
  -R '^gpu[.]golden[.]'
```

Expect `gpu.golden.aw_light_mask.translation` on the host and
`gpu.golden.aw_light_mask.metal` on macOS. Check the skipped list even
when CTest exits successfully. A skipped Metal test leaves pixel execution
unverified. See [shader goldens](docs/testing/SHADER_GOLDENS.md) for the
expected colors, how to review a change and how to add another fixture.
