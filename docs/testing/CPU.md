# CPU checks with generated inputs

Start at the repository root with the [Release prerequisites](../../README.md#build-and-test)
and the same Python environment. Use separate build directories for static,
fixture and first-touch configurations. Inspect the [registered tests](../../src/cpu/targets.cmake)
before interpreting a result. Report individual skips and missing tests
even when CTest returns success.

## Static and checked memory

Run the [signed worker check](README.md#check-a-generated-static-worker)
for launch and program selection. In that same static build, run these
three focused controls for [memory access](../architecture/CPU_RUNTIME.md#when-a-memory-access-is-safe).

```sh
cmake --build build --parallel 4 --target native_memory_test native_memory_stats_test fex_arena_test
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^cpu[.](native_memory|native_memory_stats|fex_arena)$'
```

- [Native memory](../../tests/cpu/native_memory.cpp) checks atomic updates,
  page boundaries, grant revocation, fences and indexed windows.
- [Memory counters](../../tests/cpu/native_memory_stats.cpp) check which
  validations and transfers the diagnostic build records.
- [Arena](../../tests/cpu/fex_arena.cpp) checks sparse placement and
  backing identity through protection changes and partial unmapping.

For a compiler change also run the [offline reference checks](../architecture/STATIC_REFERENCE.md).
After changing job scheduling, run `python3 -B tests/cpu/test_arm_compile_schedule.py`.
It simulates compiler completion on a virtual clock.

## Generated programs and services

Configure `build-fixture` as in the [registry test](../architecture/PRETRAINED.md#test-registry-selection-without-private-inputs).
That build enables the native fixture and service resume. Check all three
tests, including the registry control.

```sh
cmake --build build-fixture --parallel 4 --target \
  native_programs_test native_graph_test native_service_resume_test
ctest --test-dir build-fixture --no-tests=error --output-on-failure \
  -R '^cpu[.](native_programs|native_graph|native_service_resume)$'
```

[Registry selection](../../tests/cpu/native_programs.cpp) must reject an
ambiguous match. The [graph fixture](../../tests/cpu/native_graph.cpp)
checks generated execution at different budget cuts. The
[service control](../../tests/cpu/native_service_resume.py) checks eligible
returns, missed continuations and refill counts. Repeating a service to
cover a missed return would duplicate guest-visible work.

## First-touch controls

Use a fresh build with the wheel and checked source archive from the
Release setup. Keep any compatible FEXCore prefix separate from diagnostic
patches. This build deliberately has no prelinked header.

```sh
cmake -S . -B build-touch -G "Unix Makefiles" \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DPS5_CPU=ON \
  -DPython3_EXECUTABLE="$(command -v python3)" \
  -DUNICORN_ROOT="$PWD/build/deps/unicorn" \
  -DPS5_UNICORN_ARCHIVE="$PWD/build/deps/unicorn-2.1.4.tar.gz" \
  -DPS5_FEXCORE=ON -DPS5_FEX_CHECKED_IR=ON -DPS5_FEX_REPLAY=OFF \
  -DPS5_ARM_STATIC_LAUNCH=OFF -DPS5_CPU_AUTO_PGO=OFF
cmake --build build-touch --parallel 4 --target \
  cold_capability_test cold_guest_test fex_frontend_chain_test cold_recipes_test
ctest --test-dir build-touch --no-tests=error -V -R '^cpu[.]cold_capability$'
ctest --test-dir build-touch --no-tests=error --output-on-failure \
  -R '^cpu[.]cold_(guest|first_touch|recipes|recipe_session)$'
```

Read the [capability probe](../../tests/cpu/cold_capability.py) first.
`simulated=0` describes the actual host. `simulated=1` deliberately vetoes
JIT support in a second signed executable. Expect 15 native instructions
on a supported host. `native=unavailable` only verifies checked recovery
in the probe. Exclude skipped native checks from coverage and timing.

The guest pair covers a disabled control and [first-touch handoff](../../tests/cpu/cold_guest.py).
The [storage test](../../tests/cpu/cold_recipes.cpp) checks stale and
corrupt inputs. The [session test](../../tests/cpu/cold_recipes.py) checks
that a warm hit supplies a hint and a cold run avoids storage. To investigate a specific lowering, list the other
controls with `ctest --test-dir build-touch -N -R '^cpu[.]cold_'`.
Build the corresponding targets before running them.

| Change | Examples of focused tests |
| --- | --- |
| Register widths, extensions and flags | `cpu.cold_narrow`, `cpu.cold_widen`, `cpu.cold_compare`, `cpu.cold_condition` |
| Stack, addressing and stores | `cpu.cold_stack`, `cpu.cold_load_tail`, `cpu.cold_store_imm`, `cpu.cold_grants` |
| Shifts, multiplication and vector state | `cpu.cold_shift`, `cpu.cold_imul`, `cpu.cold_vex` |
| Dispatch, recompilation and ownership | `cpu.cold_links`, `cpu.cold_rebuild`, `cpu.cold_owner`, `cpu.cold_threads` |

For scheduler and helper diagnostics use the separate
[synthetic CPU experiments](../../experiments/cpu/README.md).
