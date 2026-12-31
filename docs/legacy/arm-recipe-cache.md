# Experimental ARM loop recipes

> This experiment caches first-touch compiler hints. The
> [static worker cache](../architecture/STATIC_COMPILATION_ARCHITECTURE.md#worker-cache)
> stores a signed executable for the selected code.

The cache holds optimization hints for the trusted in-process ARM compiler.
A hit can skip the sampling threshold for a reached loop. The owner still
decodes the actual immutable instructions, checks the block shape and
generation, then asks the local emitter to build a fresh product. There
are no executable pages, guest instructions, registers, grants, pointers
or serialized compiler objects in this format.

## Storage

* `PS5_EXPERIMENT_ARM_COLD=1` and an existing absolute, owner-controlled
  `PS5_ARM_CACHE_ROOT` enable storage. `PS5_ARM_COLD_CASE=cold` and unknown
  case values disable access. A dedicated empty root exercises first use.
* SHA-256 of the versioned C2 descriptor, emitter options, actual host
  features and emitter revision identifies an entry. The descriptor covers
  the full loaded image digest, base, size, program ABI, generator, ownership
  and checked service ABI. Increment the emitter revision when interpretation
  or applicability changes.
* A little-endian 144-byte header repeats the key, format, count and record
  digest. Each 44-byte record contains a relative offset, size, recipe kind
  and dependency digest. Register-only loops span at most 16 instructions
  of at most 15 bytes each. The owner checks exact coverage and legality.
  A checksum detects corruption. It supplies no authority to execute code.
* The private `arm-recipes-v1` directory holds up to 16 files of 4,096
  recipes each and one temporary file. A directory lock serializes writers.
  File locks pin live entries against replacement and eviction. After
  writing and syncing the temporary file, a writer renames it atomically.
  The next writer discards an interrupted staging file. On contention,
  a caller skips the optional operation. No guest deadline is added.

`ARM_RECIPE` reports phase, result, file read and write attempts, validated
or persisted record count, metadata bytes, elapsed nanoseconds and eviction
count. File attempts include failed validation and abandoned staging.
The number of hints on disk does not establish that a compiler used them.

## Reproduce the storage check

Build `cold_cache_test` in a checked Release build. Run `ctest -R
'^cpu.cold_cache$'` in the build directory, then
`./cold_cache_test --benchmark` under the shared benchmark lease. The
fixture exercises empty and repeated loads, changed images and options,
stale ABI, malformed offsets with recomputed checksums, interruption, two
processes writing, active-reader protection, eviction and symlink rejection.

One shared-host storage run used 31 alternating hit and miss pairs after
the first store. The timed load includes hashing the supplied RX image.
The first store is a single observation. All durations below are elapsed
microseconds and exclude guest execution, image mapping and code emission.

| Synthetic image | Hints | File bytes | Store | Hit median / p95 | Miss median / p95 |
|---|---:|---:|---:|---:|---:|
| 4 KiB | 1 | 188 | 291.5 | 37.0 / 46.2 | 24.9 / 29.5 |
| 2.5 MiB | 128 | 5,776 | 1,326.1 | 1,023.4 / 1,062.3 | 983.4 / 1,039.0 |

The hit costs more than an empty lookup. A net benefit depends on avoiding
enough sampling or baseline execution. These timings establish neither a
gameplay improvement nor native machine-code reuse.

## Checked owner integration

The no-header checked CPU inspects only the immutable executable allocation
containing its first owner PC. A program with multiple executable allocations
therefore has partial recipe coverage. The cache never retains an RX pointer.
A text-epoch change invalidates outstanding hints. Only completed promotions
in the final epoch are eligible for saving. At teardown the owner takes
that snapshot, joins the optimizer, releases its file lease and rechecks
the current image before saving a changed batch. Unchanged batches avoid
disk writes. A miss leaves the normal first-touch compiler running.

```mermaid
flowchart LR
    RX[Loaded RX allocation] --> Find[Validate recipe file]
    Find -->|Hit| Hint[Offer offsets for this epoch]
    Find -->|Miss| Sample[Count taken edges]
    Hint --> Decode[Decode reached PC locally]
    Sample --> Decode
    Decode --> Check[Check register loop and epoch]
    Check --> Emit[Emit ARM locally]
    Emit --> Install[Publish on owner]
    Install --> Save[Save completed hints after drain]
```

Build `cold_recipes_test` with checked FEX IR and no linked header. Run
`cpu.cold_recipes` for direct compiler checks, then `cpu.cold_recipe_session`
for three separate processes against one temporary directory. The first
uses warm policy with an empty directory. The second consumes its generated
hint. The last uses the strict cold policy against the populated directory.
Cold policy performs no file reads or writes. No preflight path is changed.

In two shared-host Release repetitions of the process fixture, each initial
miss saved one 188-byte record file. Both hits moved the optimization
request to the first two-iteration visit. Both misses waited until the
following 128-iteration visit. The hits consumed one hint each and took
81.083 and 89.042 microseconds for session cache preparation. Both emitted
84 bytes of fresh ARM code, with 208 and 250 nanoseconds of publication
time. The optimized loop ran 49 times on both paths. The fixture sleeps
between calls to let the worker finish, so these observations cannot
establish a throughput improvement or application-level startup time.
`ARM_RECIPE_SESSION` measures cache preparation separately from compiler
setup and reports hints actually consumed by a matching decoded block.
