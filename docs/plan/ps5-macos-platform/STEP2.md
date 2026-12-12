# Step 2 integration evidence

On 2026-12-12, the macOS 26.7.3 arm64 Release build with Apple Clang 21 and Unicorn 2.1.4 passed all 23 tests, including four opt-in private checks. A separate build without the private image and with `PS5_CPU=OFF` passed all 11 tests. The host runs included Metal. Restricted environments can skip hardware tests when cache queries or a Metal device are unavailable. The original Python startup test trapped under that restriction, so it now checks the signed worker first.

## Content and preflight

For each generated guest, the directory and image returned identical descriptors, listings, file bytes, SHA-256 hashes and process plans. The tests vary stream placement, order, filename and compression. They exercise malformed images, escaping symlinks, invalid metadata and traversal. The isolated content suite also passed with address and undefined behavior sanitizers.

The [appendix](PLAN.md#appendix--first-private-compatibility-fixture) image matched its hash before and after the run. The read-only checks covered both boot checksums, all 2,899 PFSC blocks, the logical exFAT digest, 26 files, six directories, metadata and the canonical entry digest. All five loadable segments matched the backup at different physical offsets. Only the opt-in comparison test reads the backup.

**Startup remains blocked.** The first blocker is `eboot.bin:unsupported_wrapper:fakelib/libSceAgcDriver.sprx`. Of 17 direct dependencies, 14 had no candidate in the search paths, two had unsupported candidate wrappers and one had an unsupported library type. The rejected libc candidate declared three dependencies of its own. They are reported separately and do not enter the selected graph. No private code executed.

| Main relocation | Count | Decision |
| --- | ---: | --- |
| Type 8 | 2,812 | Relative writes planned |
| Types 1 and 6 | 2 and 3 | Five unresolved startup writes |
| Type 7 | 406 | Deferred unresolved calls, no callable thunk |

Use `ps5run check` as described in the [build instructions](../../../README.md) for the local record of each module, symbol, target and reason. Keep the resulting report local.

## Execution and timing

Raw and loader-backed A → B → A matched at each service exit with EAX 42, 13 and 42. B observed −22 after calling the library export. Replacing the export failed before CPU creation. A still passed after that failure.

Serialized Unicorn passed seeds 0–99 with 200,000 locked increments per seed, payload 12,345 and distinct TLS values 101 and 102. The integrated run passed 20 cold launches (p95 17.44 ms) and 100 cancellations after loop progress (maximum 0.0056 ms from request to return). The synthetic tick benchmark includes budget yields and 64 service round trips. Peak memory was 5,423,104 bytes and the service-only batch took 46.98 µs.

| Batch after 100 warmups | p50 ms | p95 ms |
| --- | ---: | ---: |
| 1 | 11.083 | 12.228 |
| 2 | 11.351 | 12.469 |
| 3 | 11.403 | 12.464 |

The worst integrated p95 exceeded the provisional 10 ms target. Isolated runs varied from 5.31 to 15.19 ms. Profiling showed instruction hooks and flag handling among the costs. Keep exact bounds and diagnostic-only status. Replay one seed with `build/ps5_serialized 42`.

The separate Step 1 comparison again failed locked increments with parallel engines. Rosetta again failed TLS and code placement and lacks guest isolation. Neither mode qualifies for real input. No result here establishes real-game performance or complete host-call mediation.

## Offline graphics

The pinned C1 input reproduced 18 packets, draws at 58 and 85 and releases at 88 and 96. Removing the referenced table failed at word 37. Truncation failed at word 96. Independently, the synthetic Metal test verified 1,024 exact clear pixels, 496 blended interior samples and fence value 7. The triangle uses original test commands and Metal shaders. A live submission and a translated guest frame remain unobserved.
