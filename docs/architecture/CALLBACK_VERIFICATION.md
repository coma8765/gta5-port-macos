# Static callback verification

[Issue 1619](https://github.com/coma8765/gta5-port-macos/issues/1619) asks
whether to enable either comparator experiment. **Keep both opt-in.**
Only the proven search removed guest work. The sort control already
completed every proven sort synchronously. No new direct entry emerged
for effectful or lifecycle callbacks. See the [routing matrix](STATIC_COMPILATION_ARCHITECTURE.md#callback-selection-and-lifecycle).

## Comparison

The runtime and generator are identical in master `39ca8335` and test
commit `5776e3ba`. The counters-only series ran on `b423fc2a` over
`84878cca`. Rebase to `fd0a3fd8` preserved the same regression
(`b640ada5`), runtime, generator and fixed shader tools. Intervening
changes affected offline shader analysis.
The [signed regression](../../tests/runtime/static_worker.py)
now crosses both switches for every comparator fixture and the changed
once target. Each process sets both values explicitly.

| Arm | PS5_EXPERIMENT_CALLBACK_PROOFS | PS5_EXPERIMENT_BSEARCH |
| --- | ---: | ---: |
| C | 0 | 0 |
| Q | 1 | 0 |
| B | 0 | 1 |
| X | 1 | 1 |

All arms retain [service resume](../../experiments/live/arm_launch.hpp)
(#1601), [runtime sort verification](../../experiments/live/scoped_qsort.hpp)
(#1602) and checked fallback. No title-specific selection. The target was
a repeatable reduction in elapsed milliseconds at identical guest results,
with no unexplained state or fault differences.

Apple silicon Mac15,7, 12 logical CPUs, 36 GiB, Apple Clang 21, Xcode 26.5,
Python 3.15.3, Capstone 5.0.7, checked FEXCore and Unicorn 2.1.4. Release
`-O3 -DNDEBUG`, no PGO. Shared lease for foreground builds and tests,
exclusive [host lock](../../tools/ssh_bench.py) for measurements. One
process at a time. The lease excludes cooperating jobs only. Load averages
include this experiment. The host was busy during the repeat, particularly
the last four workloads. Treat their timings as inconclusive. No outlier
removal or statistical significance claim.

## Signed workers

For each [generated source](../../tests/runtime/scoped_validation_fixture.cpp)
use the same signed executable across arms. Run one diagnostic pass per
arm in CQBX order, then time CQBX, XBQC, QXCB and BCXQ with all three
profilers and validation off. Set the three switches to zero explicitly.
[Detailed FEX timing](../../src/cpu/fexcore.cpp#L2175-L2184) defaults on.
The initial series left it unset and was discarded. Require `FEX_TIMING counters_only`
and no callback or scoped timing rows for every timed launch.
Each arm occupies every position once.
Measure blocking subprocess wall time with `time.perf_counter_ns()`,
including process creation, qualification, execution and exit. The terminal
unresolved import (exit 1) follows guest assertions. Require one static
admission and the expected stop. The intervals include substantial launch
noise. Differences below are arm median minus C median in ms. A negative
number means less elapsed time. Ranges are minima to maxima.

| Fixture | Iterations | Load (1 min) | C median (range) | Q Δ | B Δ | X Δ |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| sort-proof | 12161 | 10.58 | 720.10 (706.04–749.33) | -5.22 | +18.72 | -10.91 |
| search-proof | 2000 | 9.5 | 745.85 (713.06–768.02) | +7.58 | -34.42 | +5.01 |
| sort-mixed | 12000 | 8.74 | 857.09 (841.54–1097.30) | +81.65 | +6.79 | +11.10 |
| search-effects | 2000 | 10.86 | 909.77 (790.26–1051.69) | +75.57 | +20.01 | +46.35 |
| once-targets | 1 | 11.64 | 1312.53 (1065.82–1425.62) | +90.01 | +117.38 | -28.02 |
| sort-hit | 12000 | 26.38 | 908.97 (841.96–1048.18) | +76.82 | +31.85 | +56.57 |
| sort-miss | 12000 | 24.99 | 984.12 (877.49–1191.59) | +103.16 | +1.78 | +27.74 |
| search-guards | 3 | 20.7 | 960.33 (845.07–1044.58) | -24.01 | +9.64 | +164.73 |
| sort-effects | 12000 | 17.61 | 1131.09 (994.28–1286.03) | +67.37 | +21.45 | -46.94 |

<details>
<summary>Process samples in round order, ms</summary>

| Fixture | Arm | Samples | Median (range) |
| --- | --- | --- | --- |
| sort-proof | C | 718.463, 749.334, 721.74, 706.038 | 720.10 (706.04–749.33) |
| sort-proof | Q | 713.605, 716.447, 716.154, 706.569 | 714.88 (706.57–716.45) |
| sort-proof | B | 754.979, 821.828, 722.665, 718.65 | 738.82 (718.65–821.83) |
| sort-proof | X | 714.476, 804.593, 703.898, 695.866 | 709.19 (695.87–804.59) |
| search-proof | C | 734.506, 757.193, 713.057, 768.025 | 745.85 (713.06–768.02) |
| search-proof | Q | 771.179, 723.534, 739.1, 767.759 | 753.43 (723.53–771.18) |
| search-proof | B | 714.075, 695.848, 714.696, 708.784 | 711.43 (695.85–714.70) |
| search-proof | X | 749.498, 732.8, 753.293, 752.216 | 750.86 (732.80–753.29) |
| sort-mixed | C | 1097.3, 868.842, 841.54, 845.347 | 857.09 (841.54–1097.30) |
| sort-mixed | Q | 944.946, 932.547, 875.053, 1067.14 | 938.75 (875.05–1067.14) |
| sort-mixed | B | 871.316, 917.568, 851.999, 856.447 | 863.88 (852.00–917.57) |
| sort-mixed | X | 867.93, 858.345, 868.468, 874.19 | 868.20 (858.35–874.19) |
| search-effects | C | 1051.69, 951.949, 867.59, 790.26 | 909.77 (790.26–1051.69) |
| search-effects | Q | 1163.36, 1016.13, 954.549, 860.971 | 985.34 (860.97–1163.36) |
| search-effects | B | 1096.58, 1001, 858.571, 836.538 | 929.78 (836.54–1096.58) |
| search-effects | X | 988.777, 943.329, 968.908, 834.386 | 956.12 (834.39–988.78) |
| once-targets | C | 1425.62, 1345.87, 1279.19, 1065.82 | 1312.53 (1065.82–1425.62) |
| once-targets | Q | 1301.29, 1613.06, 1407.98, 1397.1 | 1402.54 (1301.29–1613.06) |
| once-targets | B | 1408.56, 1469.81, 1409.82, 1450.01 | 1429.91 (1408.56–1469.81) |
| once-targets | X | 1161.35, 1954.28, 1374.87, 1194.15 | 1284.51 (1161.35–1954.28) |
| sort-hit | C | 1048.18, 907.8, 910.139, 841.963 | 908.97 (841.96–1048.18) |
| sort-hit | Q | 1017.7, 953.889, 1019.74, 914.853 | 985.79 (914.85–1019.74) |
| sort-hit | B | 1075.76, 1017.66, 854.615, 863.979 | 940.82 (854.62–1075.76) |
| sort-hit | X | 970.042, 961.038, 990.689, 925.085 | 965.54 (925.09–990.69) |
| sort-miss | C | 994.973, 973.26, 877.49, 1191.59 | 984.12 (877.49–1191.59) |
| sort-miss | Q | 1134.32, 1029.57, 1040.24, 1157.96 | 1087.28 (1029.57–1157.96) |
| sort-miss | B | 1011.56, 978.596, 912.827, 993.188 | 985.89 (912.83–1011.56) |
| sort-miss | X | 1016.86, 1006.84, 963.059, 1078.45 | 1011.85 (963.06–1078.45) |
| search-guards | C | 952.916, 845.067, 1044.58, 967.749 | 960.33 (845.07–1044.58) |
| search-guards | Q | 921.457, 934.311, 938.332, 1074.12 | 936.32 (921.46–1074.12) |
| search-guards | B | 1005.17, 1218.93, 859.718, 934.764 | 969.97 (859.72–1218.93) |
| search-guards | X | 1186.52, 1146.87, 975.68, 1103.25 | 1125.06 (975.68–1186.52) |
| sort-effects | C | 1286.03, 1126.67, 1135.52, 994.284 | 1131.09 (994.28–1286.03) |
| sort-effects | Q | 1284.46, 1240.95, 1155.96, 941.333 | 1198.46 (941.33–1284.46) |
| sort-effects | B | 1208.58, 1096.51, 1068.48, 1285.47 | 1152.54 (1068.48–1285.47) |
| sort-effects | X | 1237.16, 1152.95, 1015.36, 889.908 | 1084.15 (889.91–1237.16) |

</details>

## Cold and warm preparation

Both switches are [read at execution](../../experiments/live/scoped_live.cpp#L392-L401).
The [generator](../../tools/arm_entries.py#L54-L74) emits the same typed
inventory even with both off. Turning on either adds zero compiler jobs,
metadata bytes or worker bytes to that artifact. These measurements
include the shared proof infrastructure. There is no descriptor-free
control here, so its incremental cost is unknown.

For each proof source, repeat the same four orders. Before every cold
sample move only the disposable worker slot aside. Immediately repeat
the identical helper command for warm reuse. Require a cold miss, strict
signature verification, then a hit with zero emit, compile, link and sign
time. Cold refers to the worker cache. OS file caches remain intact.
Use [ARM_PREBUILD](../../tools/arm_prebuild.py) wall stages. Generation
excludes discovery. Cold total includes extraction, identity and publication.
Warm total includes verification. RSS is Darwin `/usr/bin/time -l` maximum
resident set size for the helper invocation, not summed simultaneous
compiler memory. [All build observations](callback_builds.csv) include
sizes in bytes and one-minute load before each round.

| Fixture | Arm | Discovery ms | Generation ms | Compile ms | Link ms | Sign ms | Cold ms | Warm ms | Cold RSS MiB | Warm RSS MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| sort-proof | C | 1.58 (1.57–1.63) | 56.19 (55.97–56.33) | 972.63 (970.26–973.98) | 101.86 (101.57–103.49) | 47.25 (43.89–51.10) | 1274.45 (1269.26–1279.36) | 94.28 (93.95–94.87) | 201.73 (201.56–201.84) | 41.82 (41.77–42.12) |
| sort-proof | Q | 1.59 (1.58–1.60) | 56.27 (56.01–57.13) | 974.27 (973.19–975.96) | 102.44 (100.53–102.84) | 52.97 (44.12–55.54) | 1282.82 (1270.50–1289.13) | 95.00 (94.19–98.27) | 201.78 (201.53–201.86) | 41.77 (41.67–41.91) |
| sort-proof | B | 1.58 (1.56–1.60) | 56.39 (56.14–56.89) | 980.13 (974.16–983.56) | 104.44 (101.72–134.11) | 52.41 (43.86–53.55) | 1286.56 (1280.17–1322.90) | 94.12 (93.94–96.36) | 201.77 (201.67–201.89) | 41.78 (41.59–41.94) |
| sort-proof | X | 1.61 (1.56–1.62) | 56.47 (56.36–56.55) | 975.03 (972.78–984.68) | 102.56 (100.92–107.20) | 44.95 (43.59–49.79) | 1274.11 (1272.68–1294.78) | 94.22 (94.07–103.68) | 201.65 (201.53–201.81) | 41.78 (41.75–41.80) |
| search-proof | C | 2.39 (2.35–2.44) | 61.33 (59.88–63.05) | 980.83 (977.52–984.30) | 104.05 (100.46–108.05) | 54.10 (52.83–55.46) | 1299.50 (1287.97–1309.87) | 94.54 (94.35–95.80) | 201.69 (201.59–201.72) | 41.86 (41.80–41.95) |
| search-proof | Q | 2.36 (2.34–2.39) | 60.63 (60.32–60.70) | 975.79 (973.66–980.33) | 105.12 (102.52–110.38) | 53.01 (45.58–54.19) | 1293.47 (1280.91–1299.31) | 96.38 (94.67–103.65) | 201.86 (201.73–201.92) | 41.85 (41.69–41.86) |
| search-proof | B | 2.37 (2.37–2.40) | 60.90 (60.32–61.12) | 977.63 (976.84–1007.12) | 101.66 (100.82–105.31) | 53.15 (49.52–54.10) | 1292.48 (1285.03–1320.67) | 94.19 (94.08–95.38) | 201.75 (201.56–201.92) | 41.79 (41.72–41.89) |
| search-proof | X | 2.38 (2.36–2.38) | 60.76 (60.59–60.91) | 980.69 (975.25–984.80) | 101.46 (100.64–102.76) | 51.48 (44.70–56.19) | 1290.78 (1285.29–1296.49) | 94.02 (93.77–96.31) | 201.68 (201.56–201.70) | 41.81 (41.69–41.89) |

Both proof workers carry two [12-byte records](../../src/cpu/native_program.hpp#L30-L38)
each. Their signed sizes were 15,580,704 bytes (sort) and 15,597,600
bytes (search), invariant across samples. Each cache manifest was 153
bytes. Count the callback elements in the linked
[Program](../../src/cpu/arm_native.hpp) using [linked_program](../../tools/linked_program.py)
to locate the programs symbol and map its first element. For this arm64
layout the final span count is at byte 192 (seven preceding 16-byte spans,
72-byte descriptor and the final span's pointer). Multiply by 12 for the
logical payload, excluding alignment and unrelated owner tables.

## Attribution and parity

Separate [diagnostics](../../experiments/live/callback_profile.md) passed
36/36 generated comparisons to the expected terminal marker (nine fixtures
times four settings). All 144 measured processes reached that marker.
For each row the count of matched returns equals invocations. No callback
handoffs, unmatched returns, pending requests, cancellations or profile
loss in the measured families. Total retired is FEX native plus fallback
instructions. Checked retirement is a subset of fallback. Entries and
native charges come from ARM_CHECKED_SUMMARY. Counts apply to every arm
unless narrowed in the table.

| Fixture | Requests | Synchronous | Invocations | Owner entries | Native charges | Checked retired | Total retired |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| sort-proof | 12161 | 12161 | 0 | 12165 | 656717 | 0 | 668881 |
| search-proof C,Q | 10000 | 0 | 22000 | 32004 | 362024 | 100000 | 504027 |
| search-proof B,X | 10000 | 10000 | 0 | 10004 | 230024 | 0 | 240027 |
| sort-mixed | 12000 | 0 | 60000 | 42004 | 930023 | 630000 | 1692026 |
| search-effects | 10000 | 0 | 22000 | 32004 | 604024 | 100000 | 746027 |
| once-targets | 3 | 1 | 2 | 10 | 76 | 17 | 104 |
| sort-hit | 12000 | 0 | 60000 | 72004 | 1320023 | 300000 | 1692026 |
| sort-miss | 12000 | 0 | 60000 | 12004 | 540023 | 960000 | 1692026 |
| search-guards | 4 | 1 | 3 | 11 | 75 | 12 | 100 |
| sort-effects | 12000 | 0 | 60000 | 72004 | 1188023 | 300000 | 1560026 |

* Q and X reused 12,161/12,161 sort proofs. C and B decoded all of
  them. The Q median decreased 5.22 ms and X decreased 10.91 ms against
  C with overlapping ranges. No reliable saving.
* B and X specialized 10,000/10,000 proven searches. The B median was
  34.42 ms lower than C (faster in three of four rounds). X was
  5.01 ms slower than C despite removing the same work. Background
  load and launch variance limit confidence in elapsed savings. The [Release loop](../../experiments/live/scoped_bsearch.hpp#L66-L80)
  has a shifted add and MADD, two indirect checked reads and an inline
  CMP with B.EQ and unsigned B.LO. No comparator call in that loop.
  This is evidence on a concentrated synthetic workload only.
* No specialization on mutable searches or on the three nonempty guards
  (alias, short stride, incomplete extent). The empty operation needs no
  comparison. Search fixtures check ordered pointers, exact return, stack
  and residual frame across duplicate keys, misses and a page split.
* All four effectful sort distributions had 0/12,000 usable proofs.
  Q and X recorded unsupported for sort-effects and absent for the three
  writable selectors. Runtime decoding also declined. Each comparison
  recorded its ordered operands. Hit, mixed and miss placed 100%, 50%
  and 0% of bodies in compiled execution with the same total retirement.
  One extra entry per compiled comparison and 13 extra native charges
  match [the existing route](https://github.com/coma8765/gta5-port-macos/pull/2270).
  No incremental dispatch saving. The switch deltas on ineligible samples
  illustrate noise and possible guard cost.
* Once followed failure, changed target success and already set in order.
  Zero eligible direct entries. Other lifecycle families have no candidate
  route, hence no measured gain or incremental build stage. See the
  [lifecycle controls](https://github.com/coma8765/gta5-port-macos/pull/2297).

Terminal JSON and validation reports matched across arms. For proven
searches compare retained services and current arguments, results and
statuses without event numbers because the eliminated calls remove
dispatches. History is bounded to 256 on long runs. The small regression
covers every service. [Registry checks](../../tests/cpu/native_programs.cpp)
cover stale epochs, remapping, incompatible signatures and a fault after
a committed store. [Service checks](../../tests/services/batch12.cpp)
cover invalid frames, target changes and fault ordering. No unexplained
difference in these checks. They do not compare every guest memory byte.
## Reproduction

Use a fresh disposable build and the [Release dependencies](../../README.md#build-and-test).
Set DEPS to the local prefixes and archives. Run from the repository root
with a clean PS5 environment. Keep all outputs in private local storage.

```bash
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" PYTHONPATH="$DEPS"
B="$PWD/../build"
peer() { python3 -B tools/bench_peer.py --wait 900 -- "$@"; }
common=(-G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DPS5_CPU=ON
  -DPython3_EXECUTABLE="$(command -v python3)" -DPS5_FEXCORE=ON -DPS5_FEX_CHECKED_IR=ON
  -DPS5_CPU_AUTO_PGO=OFF -DPS5_SSH_BENCH=OFF -DFEX_ROOT="$DEPS/fex"
  -DPS5_STB_VORBIS_FILE="$DEPS/stb_vorbis.c" -DPS5_UNICORN_ARCHIVE="$DEPS/unicorn-2.1.4.tar.gz")
peer cmake -S . -B "$B" "${common[@]}" -DPS5_ARM_STATIC_LAUNCH=ON
peer cmake --build "$B" --parallel 4 --target scoped_validation_fixture ps5_native_text ps5_live ps5run \
  scoped_workers_test scoped_cxx_lifetime_test batch12_test scoped_callback_test scoped_sort_test \
  scoped_plugins_test scoped_tls_test
checked=("$B"/deps/checked-*/prefix)
peer cmake -S . -B ../fixture "${common[@]}" -DPS5_ARM_STATIC_LAUNCH=OFF \
  -DPS5_ARM_NATIVE_FIXTURE=ON -DUNICORN_ROOT="${checked[0]}"
peer cmake --build ../fixture --parallel 2 --target native_programs_test
peer ctest --test-dir ../fixture --no-tests=error -R '^cpu[.]native_programs$'
peer ctest --test-dir "$B" -j4 --no-tests=error --output-on-failure \
  -R '^(cpu_control|runtime[.](session|bounded|native_boundary|native_startup|scoped_callback|scoped_workers|scoped_tls|scoped_plugins|traps|indirect|native_seeds|native_text|native_libraries)|services[.](batch12|scoped_sort|scoped_cxx_lifetime))$'
peer ctest --test-dir "$B" -j1 --no-tests=error --output-on-failure -R '^runtime[.]static_worker$'
peer cmake --build "$B" --parallel 2 --target service_timer_fixture batch10_test batch11_test
peer ctest --test-dir "$B" -j3 --no-tests=error --output-on-failure \
  -R '^(services[.](batch10|batch11|calibration)|integration[.]animal_well[.]runner|gpu[.]shader_report)$'
peer ctest --test-dir "$B" -j1 --no-tests=error --output-on-failure -R '^runtime[.]scoped_recycle_live$'
# Acquires its own exclusive lease
ctest --test-dir "$B" --no-tests=error --output-on-failure -R '^runtime[.]cold_preparation$'
xcrun otool -tvV "$B/CMakeFiles/live_session.dir/experiments/live/scoped_live.cpp.o"
```

The original signed test passed. All 26 candidate tests passed, including
the registry, 17 focused tests, signed worker, five service and tooling
checks, recycle and cold preparation. No failures, skips or missing
selections.

The following commands show one sample. Run the series from Python inside
`with tools.ssh_bench.host_lock(wait=1800):` after importing the module.
Generate each fixture once with the iteration count above. Use the two
arm values from the table, keep the prepared path fixed for timing and
store stdout and stderr locally. Add `--validate-runtime` and set
`PS5_CALLBACK_TIMING`, `PS5_FEX_TIMING` and
`PS5_EXPERIMENT_SCOPED_CPU_TIMING` to 1 only for attribution.

```bash
"$B/scoped_validation_fixture" "$GAME" "$N" "$MODE"
export PS5_EXPERIMENT_ARM_STATIC=1 PS5_EXPERIMENT_CALLBACK_PROOFS="$Q" PS5_EXPERIMENT_BSEARCH="$BSEARCH"
export PS5_CALLBACK_TIMING=0 PS5_FEX_TIMING=0 PS5_EXPERIMENT_SCOPED_CPU_TIMING=0
worker=$(/usr/bin/time -l python3 -B tools/arm_prebuild.py --build-dir "$B" --source "$GAME")
codesign --verify --strict "$worker"
"$worker" "$GAME" --execute-session --native-arm64 --large-mappings
```

## Animal Well on the same Mac

**First confirmed Metal presentation remains unverified.** The console
reported locked before and after the windowed runs. The presenter counts
a frame as shown only after a [positive drawable timestamp](../../experiments/live/window.mm#L132-L139).
No `WINDOW first_presented=1` arrived. There are zero valid observations
for process launch or guest admission through first presentation. Neither
elapsed time, a speedup, nor displayed FPS can be inferred from completed
commands. Keep the [parent verification](https://github.com/coma8765/gta5-port-macos/issues/1611)
open for a visible desktop.

A separate C launch with readback off initially used the FEX default.
The corrected retry explicitly disabled all three timing flags and
confirmed counters-only operation. It admitted the static owner with
no CPU compilation or new shader jobs. At the bounded stop it had 109
completed display commands, zero errors and zero shown. Its starting
one-minute load was 16.37. Reject this attempt and stop the timing
series at C because the required endpoint was absent.

One untimed priming launch populated the shader store. For each of C, Q,
B and X in that order, restore a byte-checked copy of that initial store
with its referenced exports available. Use a fresh private HOME, cache
and working directory, no injected input, the same signed worker
(57,396,848 bytes, six callback records or 72 bytes), and Automatic.
Check the source digest before and after each run and require
`source_unchanged=true`. All four diagnostic runs admitted the static
owner. No first-touch owner or prebuild in the worker process. CPU
warm compilation was zero. The shader report showed 168 restored,
zero new jobs and zero failures per warm run. Start loads (1 minute)
were 3.78, 3.95, 3.21 and 3.57. Exclude these runs from timing because
they include profiling and readback.

| Arm | Services | Native retired | Fallback retired | Startup thread handoffs | Qsort metadata hits | Matching surfaces / 181 | Metal completed | Shown | Failed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| C | 4738318 | 72443048136 | 1836 | 2571 | 0 | 181 | 181 | 0 | 0 |
| Q | 4736248 | 72442402256 | 1867 | 2571 | 12161 | 181 | 181 | 0 | 0 |
| B | 4738964 | 72443071014 | 1829 | 2571 | 0 | 181 | 181 | 0 | 0 |
| X | 4739251 | 72443081230 | 1836 | 2571 | 12161 | 181 | 181 | 0 | 0 |

Compare the first 181 consecutive [retired surface records](../../experiments/live/scoped_readback.hpp)
against C in order, including slot, dimensions and locally recomputed
RGB digests of the referenced PPM files. There were 151 distinct RGB
digests. Stop with SIGINT after the 181st sidecar appears. A subsequent
submission can retire before shutdown. Counts above extend through that
stop. Service counts and retired work vary, so this does not establish
identical scheduling or full execution parity.

All warm arms recorded 12,161 startup sorts, all synchronous. C and B used
runtime proof throughout. Q and X reused all proofs. Zero guest comparator
invocations, returns or handoffs. No bsearch requests in either phase.
One initialization and 1,177 growth requests completed synchronously at
startup. Of 17 thread entries, 16 returned and one carried into steady
state and was cancelled at the requested stop. No unmatched returns or
profile loss. The earlier [sort](https://github.com/coma8765/gta5-port-macos/pull/2251)
and [search](https://github.com/coma8765/gta5-port-macos/pull/2271)
observations stopped at submission. They supply no displayed baseline.

Use the [shared shader tools](../user_interface/SHADERS.md#shared-shader-tools)
and a fresh build without a sibling prepared index. Prepare the permitted
source with the same helper outside timing. Under the exclusive lease
use the arm variables above and this diagnostic launch, with private
absolute paths, from the new profile directory.

```bash
HOME="$PROFILE" XDG_CACHE_HOME="$PROFILE/cache" METAL_BIN_DIR="$METAL" \
  PS5_SCOPED_READBACK_DIR="$PROFILE/frames" PS5_SCOPED_READBACK_CHANGES=1 \
  PS5_CALLBACK_TIMING=1 PS5_FEX_TIMING=1 "$worker" --window "$SOURCE" --auto
```

For the outstanding timing series, omit readback and explicitly zero all three
timing switches, repeat the balanced orders with identical restored stores and
timestamp launch, `ARM_STATIC_OWNER admitted=1` and the first positive
presentation marker using one monotonic clock. Report marker receipt
latency including callback delivery. Reject compilation, display errors
or absent confirmation. Keep all input, traces and images private.
