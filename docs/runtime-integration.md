# Runtime integration on Apple silicon

Start with a clean FEX prefix. Follow [FEXCore setup](fexcore.md) to build the pinned dependency with this checkout's patches. Point a Release build at that prefix and a compatible Unicorn installation. Enable BUILD_TESTING, PS5_FEXCORE and PS5_FEX_CHECKED_IR. Use a host with Metal and permission to run signed JIT binaries. Keep old prefixes for comparisons.

## Generated tests

```sh
cmake --build build --parallel 6 --target ps5_live ps5_inventory_probe scoped_validation_fixture \
  fex_unmap_test fex_memory_test fex_vectors_test scoped_recycle_test scoped_workers_test \
  startup_isa_test archive_stream_bench gpu_scoped_procedural_test gpu_procedural_test gpu_procedural_metal_test
ctest --test-dir build --output-on-failure -R '^(cpu_control|cpu[.]((continuous_)?fex_(unmap|memory|vectors)|continuous_fex_vector_memory|startup_(vectors|atomics))|runtime[.]scoped_(workers|recycle_.*|archive|fex|validation_live)|content[.]archive_stream|gpu[.](procedural|metal.procedural|scoped.procedural))$'
```

Check for missing or skipped cases. The main checks are

- [Memory](fex-memory.md) covers sparse backing, data holes, resetting mappings, cached translation invalidation, pending GPU writes and budget rejection.
- [Scheduling](scoped-checkpoints.md) covers 160 lifetimes on 64 slots. A generated guest also creates and joins 130 workers. It restores a checkpoint during worker 80 on Unicorn and compares the result with a fresh FEX run.
- The [CPU cases](fexcore.md) exercise representative vector and atomic encodings. Native counts include the harness. Guest contexts run cooperatively.
- Four readers use the content API over generated sparse files. An independent file reader checks each returned block. For private split installs, run `build/archive_stream_bench "$GAME"`. The two passes share an uncontrolled OS cache. This measures host archive access. To check whether the guest has read anything, use the [first-read test](scoped-first-read.md).
- The GPU tests exercise command projection, shader decoding, invalid operands and rendered Metal output on generated fixtures. They establish no coverage percentage for a private shader library.

## Compare two builds using private inputs

Provide a flat Animal Well input, a merged The Pathless install, a local matching shader library and its trusted exporter. Use a fresh private output directory outside the source tree. Never commit checkpoints, logs or frame samples.

```sh
python3 -B tools/compatibility_pair.py --baseline "$BASE" --candidate "$BUILD" \
  --animal "$AW" --pathless "$TP" --library "$LIB" --exporter "$EXPORTER" --output "$PRIVATE_OUT"
```

Both builds must contain ps5_inventory_probe and ps5_live. The comparison checks the two startup inventories, one million calls in The Pathless and a 10,000-call replay from the same baseline snapshot. Animal Well runs with checked FEX and Metal for 1,940 frames. The comparison uses the stable frame fields defined in tools/fex_bench.py and SHA-256 hashes of the saved RGBA samples. It excludes elapsed times and checks that the last 120 frames have nonblack pixels. These bounded checks do not cover full gameplay.
