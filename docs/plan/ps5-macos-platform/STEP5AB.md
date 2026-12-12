# Startup evidence and CPU qualification

## 5A — Static checks

The read-only check accounts for all 3,223 main relocations. It plans 2,812 relative writes. Five eager writes remain blocked. All 406 unresolved PLT slots have a stop-before-use policy. The initializer qualification harness refuses any deferred slot. The separate bounded harness on master exercises synthetic lazy traps and stops before use.

Read each binding together with its indexed required identity. The ELF symbol index is local to the importing module. Relative writes necessarily have symbol index zero. The ABI field records the two ELF identification bytes. It cannot establish the full calling convention. A JUMP_SLOT proves that the corresponding symbol must be callable, including when an eager slot uses the same symbol. The linker requires independent module, version and kind constraints for native undefined imports. No inferred tag correlation supplies those constraints.

| ELF symbol index | Eager relocation | Evidence | Unverified dependency correlation |
| --- | --- | --- | --- |
| 5 | Two type 1 writes with distinct targets | Data symbol | libc.prx |
| 7 | One type 6 write | Data symbol | libkernel.prx |
| 9 and 10 | One type 6 write each | Both also have type 7 call slots | libc.prx |

For this image, each DT_NEEDED is immediately followed by tags 0x61000045 and 0x61000049. Encoding their high 16-bit values as single letters starting at A, in library then module order, accounts for every imported suffix across 17 groups. The report exposes the binding indices and raw bits 32–47 in `unverified_tag_correlation`. This observation does not prove the encoding, version semantics or provider. The independent backing check finds one matching 11-character prefix for each libc-correlated eager write among the rejected library's definitions. No full name matches. The kernel-correlated write has no such prefix match there.

Fourteen dependencies have no candidate. Two wrappers are unsupported. The remaining candidate has an unsupported library type, TLS, an initializer and unsupported preinitialization metadata. Its exports and three dependencies stay outside the selected graph. Candidate observations are separate from `dependency_requirements`, where null means unknown. The main module declares DT_INIT at virtual address 0x10 and empty arrays. The private startup convention and required dependency initialization remain unverified.

The separate `private_offers` regression offers four test descriptors with matching names, kinds and ELF ABI. The reason changes from `unresolved_symbol` to `insufficient_import_evidence` on exactly five eager writes and two shared deferred slots. None bind. The provider's own module and version cannot fill gaps in the import. Both checks verify the image digest and report `executed: false`. The first blocker remains `eboot.bin:unsupported_wrapper:fakelib/libSceAgcDriver.sprx`. In the generated control, the fixture C offer resolves its single read slot and leaves the backend gate intact.

## 5B — Generated execution

Run `python3 tests/cpu/serialized.py build` alone after a Release build. The report checks the linked Unicorn version and runs eight CTest controls before measurement. A skipped or missing control blocks qualification. A failed control prevents a timing pass. Parallel guest execution is unsupported.

The generated ELF test uses the same loader plan as preflight. It maps checked segments, applies relocations, copies the relocated main TLS template, zeroes the TLS tail and calls DT_INIT followed by relocated array entries in dependency order. The guest checks the effects of three initializers. Independent assertions cover pointer bytes, entry PC, return stack, arguments, TLS and registers. An initializer in data and an unregistered trap both fail before entry.

These conventions are synthetic. RSP points to a 16-byte-aligned argc and argv vector with empty environment and AT_NULL, RDI equals RSP, and FS points to main TLS. Each initializer and entry gets fresh registers. The private entry still needs evidence for argument layout, register values, TLS layout and dependency TLS, initializer arguments and order, and return conventions. No private executable is passed to the CPU. The CLI retains `backend_unqualified`.

Before rebasing, Release CTest passed 30/30 with CPU support including five private checks and 13/13 with CPU support disabled. Neither suite skipped a test.

### Local measurements

Unicorn 2.1.4 ran x86-64 guests in one serialized engine on arm64 macOS 26.7.3 with 16 KiB host pages, Apple Clang 21.0.0 (2100.1.1.101), Release and the hardened runtime with allow-jit. Both runs passed six controls, 20/20 cold launches, 100/100 two-context cancellations and all seeds 0–99. Each seed checked 200,000 locked increments, payload 12,345 and TLS values 101 and 102. Each of three 1,000-tick batches had zero switches in single mode and 117,000 switches in paired mode.

| Run | Cold p95 | Max cancellation | Worst single p95 | Worst paired p95 |
| --- | ---: | ---: | ---: | ---: |
| Initial | 33.469 ms | 0.0213 ms | 7.292 ms | 5.635 ms |
| Repeat with aggregate timing correction | 33.959 ms | 0.0174 ms | 12.123 ms | 17.004 ms |

The repeat puts single mode above the 10 ms profiling threshold and paired mode above the 16.67 ms cutoff. Keep the serialized engine for generated diagnostics. Exclude this configuration from the provisional real-time path. The timing variation is unexplained. No game performance was measured.

### Verification on master 7862959

The rebased Release build passed 37/37 tests including six read-only private checks. The CPU-off build passed 15/15. Neither suite skipped a test. All eight qualification controls passed, including bounded startup and trap reservation. The isolated run passed 20 cold launches (29.234 ms p95), 100 cancellations (0.001125 ms maximum) and all 100 seeded schedules. Worst batch p95 was 13.882 ms single and 13.452 ms paired. Both require profiling and retesting. The earlier over-budget result remains relevant.
