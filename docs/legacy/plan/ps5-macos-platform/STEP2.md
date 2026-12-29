# Step 2 integration evidence

On 2026-12-12, the macOS 26.7.3 arm64 Release build with Apple Clang 21 and Unicorn 2.1.4 passed all 25 tests, including four opt-in private checks. A separate build without the private image and with `PS5_CPU=OFF` passed all 12 tests. The host runs included Metal. Restricted environments can skip hardware tests when cache queries or a Metal device are unavailable. The original Python startup test trapped under that restriction, so it now checks the signed worker first.

## Content and preflight

For each generated guest, the directory and image returned identical descriptors, listings, file bytes, SHA-256 hashes and process plans. The tests vary stream placement, order, filename and compression. They exercise malformed images, escaping symlinks, invalid metadata and traversal. The reader checks the active allocation bitmap, including system and root allocations. Flipping the allocation bit for the metadata cluster now fails with `exfat_free_cluster`. Zero-length empty directories and benign vendor extensions pass. Unknown critical secondary entries and truncated filenames still fail. The isolated content suite also passed with address and undefined behavior sanitizers.

The `runtime.callable` regression substitutes an object for a function while preserving the provider name and symbol name. Both an eager ELF call in preflight and the synthetic B dispatcher reject the object with `incompatible_callable`. The dispatcher checks before creating an engine. The loader tests also cover missing strong references, present weak definitions and missing weak references with and without an addend.

The [appendix](PLAN.md#appendix--first-private-compatibility-fixture) image matched its hash before and after the run. The read-only checks covered both boot checksums, all 2,899 PFSC blocks, the logical exFAT digest, 26 files, six directories, metadata and the canonical entry digest. All five loadable segments matched the backup at different physical offsets. Only the opt-in comparison test reads the backup.

**Startup remains blocked.** The first blocker is `eboot.bin:unsupported_wrapper:fakelib/libSceAgcDriver.sprx`. Of 17 direct dependencies, 14 had no candidate in the search paths, two had unsupported candidate wrappers and one had an unsupported library type. The rejected libc candidate declared three dependencies of its own. They are reported separately and do not enter the selected graph. No private code executed.

| Main relocation | Count | Decision |
| --- | ---: | --- |
| Type 8 | 2,812 | Relative writes planned |
| Types 1 and 6 | 2 and 3 | Five unresolved startup writes |
| Type 7 | 406 | Deferred unresolved calls, no callable thunk |

Use `ps5run check` as described in the [build instructions](../../../../README.md) for the local record of each module, symbol, target and reason. Keep the resulting report local.

## Execution and timing

Raw and loader-backed A → B → A matched at each service exit with EAX 42, 13 and 42. B observed −22 after calling the library export. Replacing the export failed before CPU creation. A still passed after that failure.

The CPU permission tests require the expected guest PC and fault class. Relaxed controls must reach an INT3 sentinel. The serialized report tests check schema fields for success, unavailable hosts, missing workers, worker failures and timeouts.

Serialized Unicorn passed seeds 0–99 with 200,000 locked increments per seed, payload 12,345 and distinct TLS values 101 and 102. The integrated run passed 20 cold launches (p95 30.19 ms) and 100 cancellations after both contexts resumed and made progress (maximum 0.00121 ms from cancellation request to return). The pair split the same fixed workload, including 64 service round trips. Peak memory for the pair was 5,455,872 bytes and the service-only batch took 42.95 µs.

| Batch after 100 warmups | Single p50 / p95 ms | Pair p50 / p95 ms | Pair switches per 1,000 ticks |
| --- | ---: | ---: | ---: |
| 1 | 5.243 / 5.486 | 5.179 / 5.341 | 117,000 |
| 2 | 5.293 / 5.484 | 5.176 / 5.314 | 117,000 |
| 3 | 5.251 / 5.447 | 5.182 / 5.389 | 117,000 |

The integrated retest ran without concurrent builds. A separate component run during development recorded worst p95 values of 15.12 ms for one context and 8.99 ms for two. The sampled pair run reached 14.26 ms. A three-second profile showed frequent Unicorn exit checks, flag computation and instruction hook calls. The unprofiled pair met the provisional 10 ms target in both runs. Variance precludes a speedup claim. Keep exact bounds and diagnostic-only status. Replay one seed with `build/ps5_serialized 42`.

The separate Step 1 comparison again failed locked increments with parallel engines. Rosetta again failed TLS and code placement and lacks guest isolation. Neither mode qualifies for real input. No result here establishes real-game performance or complete host-call mediation.

## Offline graphics

The pinned C1 input reproduced 18 packets, draws at 58 and 85 and releases at 88 and 96. Removing the referenced table failed at word 37. Truncation failed at word 96. Independently, the synthetic Metal test verified 1,024 exact clear pixels, 496 blended interior samples and fence value 7. The triangle uses original test commands and Metal shaders. A live submission and a translated guest frame remain unobserved.
