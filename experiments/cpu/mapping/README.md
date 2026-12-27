# Synthetic ARM memory probe

Standalone only. No runtime hook or default build target. From the repository root on macOS, use a scratch directory for the binary and CSV.

```sh
d=$(mktemp -d)
export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
xcrun clang++ -std=c++20 -Wall -Wextra -Werror -O3 -DNDEBUG -Iinclude -Isrc/cpu \
    experiments/cpu/mapping/probe.cpp src/cpu/fex_memory.cpp -o "$d/probe"
"$d/probe" --check
```

Only during an exclusive benchmark window, run the following twice with separate output files.

```sh
"$d/probe" --measure > "$d/run.csv" &&
python3 -B experiments/cpu/mapping/compare.py "$d/run.csv"
```

Each of 16 rounds rotates or reverses four modes on the same four-operation trace. One thread CPU interval covers 1,048,576 attempts including denials. Initialization, warm pointer checks against the fixture, read checksum verification and final image comparison sit outside the interval. Counts denote authorized operations even when payload is disabled.

| Mode | Pointer source | Synthetic payload |
|---|---|---|
| control | fixture | none |
| lookup | WindowCache and Window::access | none |
| payload | fixture | read and accumulate or store |
| full | WindowCache and Window::access | read and accumulate or store |

The fixture provides independent expected pointers or null for every operation. All pointers are local to synthetic allocations. Protection and fence changes occur between traces with the cache retained. The test checks the first access after each change. Only checked modes exercise production resolution. No production caller uses fixture pointers.

Compare lookup minus control with full minus payload. Their difference (full minus payload minus lookup plus control) reflects interaction, including compiler and dependency effects. Payload minus control includes read accumulation. Keep negative differences and compare both runs. Minima and maxima describe observed rounds only. Repeated patterns, compiler barriers, host caching, branch prediction and denial continuation limit generalization. The probe omits dispatch, other memory paths, real side exits, services and rendering. It cannot establish a frame percentage.
