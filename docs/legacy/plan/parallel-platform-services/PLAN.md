# Parallel PS5 service development on macOS

> **Service development history.** Check [current results](../../../STATUS.md)
> before choosing work. For a new failing call, collect a
> [runtime report](../../../testing/RUNTIME.md#read-a-validation-report).

The goal is to cover every imported function with an explicit policy, develop service families in parallel, and advance one bounded guest run at a time toward the first live game frame. This plan extends [Step 5D and Step 6 Live](../ps5-macos-platform/PLAN.md). Follow the [isolation and review process](../ps5-macos-platform/PROCESS.md) for each PR.

## Automatic launch after #54

**Review verification for #58 and #71.** Release passed 99/99 on `2fd2bd8` and 100/100 on `1c29be2` in separate clones, running the suites sequentially with the pinned decoder. Each included eight private preparation checks. Generated cases cover the minimum-normal FMA status, cancellation before PCM output, final-dispatch decoder entry, and on #71, missing worker cleanup and temporary allocation after callable deletion. These checks establish runtime behavior through the worker boundary. The next gameplay milestone remains a guest GPU submission.

The baseline on master `d5a9094` reached the deadline at 39,080 dispatches after one verified upload. Sampling every eighth dispatch attributed approximately 1.52 seconds to resource preparation, 1.16 seconds to forward copies and 0.32 seconds to repeated-byte fills. A dispatch may include instructions from several loops, so these are approximate costs.

[Runtime #55](https://github.com/coma8765/gta5-port-macos/pull/55) continues in the same session only after the texture contents, release and guest return have been checked. Each new slice discards unused time and dispatches. Automatic Launch permits at most eight slices of five seconds and 65,536 dispatches each. Diagnostic modes keep their single budget. No timeout, rejected upload or unrecognized call renews a slice.

| Qualified build | Observed progress |
| --- | --- |
| Runtime `e6813be` | Five uploads in six slices. After 54,513 dispatches and 7.017 seconds, the guest asked to grow its decoder buffer to 16 KiB from a stack frame 96 bytes deeper than the earlier caller. |
| [Launch #58](https://github.com/coma8765/gta5-port-macos/pull/58) at `ca92d53` | The nested resize returned. After 55,239 dispatches and 4.728 seconds, the guest requested a 256 KiB direct allocation for the next texture at the same additional depth. |
| AppKit at `58f2f92` | Stop cancelled the first worker before dispatch. Restart completed **20 verified uploads**, including 4,748 rows after the first texture. After 70,298 dispatches, 8,325 main returns and 5.257 seconds, the next direct allocation had no temporary pixel buffer. All eight execution slices had started. No submission was reached. |
| Launch at `e57eb89` | The guest returned from allocation, labeling and mapping. It then requested the AGC driver default owner. |
| Launch at `e5a9f58` | The guest used existing application storage for an 800 × 528 texture. All 528 row copies and padding were verified before the next guest instruction. This raised the total to **21 uploads**. The guest retained the allocation, compared shader section names eight times and requested another direct mapping. |

[Shader service #59](https://github.com/coma8765/gta5-port-macos/pull/59) handles the next pixel stage. The first qualified run with the 368-byte header and 400-byte program completed both section copies and shader creation, then reached another resource lookup. The caller skipped optional registration. The runtime reads section extents from the checked guest image, validates the two mapping results independently, and requires the copied lengths to match the shader header. Creating a shader object does not submit it to a queue.

After a pre-dispatch cancellation, the AppKit restart with repeated shader support completed **21 texture uploads and 45 guest pixel shader creations** in 7.014 seconds. The next request was a 384 KiB direct allocation. The CLI at `49a6717` confirmed the same counts and returned from mapping to the AGC driver color surface owner query after 73,212 dispatches. The image digest matched. Neither run reached a graphics submission.

The qualified CLI at `1cefb15` reached a second save mount after the color and texture driver queries and a checked update to a mapped GPU buffer. It completed 10,111 main service returns in 73,902 dispatches. Review in `700d4f0` pinned the buffer size and excluded its return address from generic copies.

[SaveData #60](https://github.com/coma8765/gta5-port-macos/pull/60) supplies a transient directory for the guest’s CREATE2 request. With the launch caller connected, the guest formatted a path and checked for a missing file before requesting the system language at dispatch 73,910. The mount exists only for this execution. No files are created.

At `160143f` the launch profile answers the system language query with US English. The guest copied 36 bytes of defaults into its application allocation and requested a sampler voice. [Sampler #61](https://github.com/coma8765/gta5-port-macos/pull/61) checks the setup, matrix, route and volume commands without rendering audio. The first loop completed 24 mono voices before the next setup differed at dispatch 74,206. Routing and gain changes do not count as playback events.

With stereo support at `9aa7ff4`, the guest completed 32 sampler voices. A second caller used a stack frame 32 bytes deeper. Retaining the selected layout through each voice’s four commands brought the total to **72 voices**. At 74,778 dispatches the guest requested a lock around another allocator. The run recorded 10,549 main service returns in 7.122 seconds and the original image digest matched.

[Mutex #62](https://github.com/coma8765/gta5-port-macos/pull/62) resolves the constructor-initialized handle at its original address. The guest locked it, mapped 64 KiB through [CPU-only direct memory #63](https://github.com/coma8765/gta5-port-macos/pull/63) and released it. The mapping was excluded from GPU registration. After 218 scalar remainder calls, a third stack layout was observed for sampler index 72. The gain update returned at `3121096`, followed by the guest’s request to attach a waveform block. This was a service boundary at 75,240 dispatches with no submission.

[Block validation #64](https://github.com/coma8765/gta5-port-macos/pull/64) allowed the guest to queue a validated block and issue PLAY on each of five voices. Only metadata is checked. No samples are rendered. At `61e3d2d` the guest requested its first worker join after 77,110 dispatches.

[Worker join #65](https://github.com/coma8765/gta5-port-macos/pull/65) resumes only the guest worker whose handle the parent supplied. Generated tests verify a worker stack fill, sibling isolation, a valid parent return and rejection of an incorrect worker stack on return. In the private run the parent remained suspended while the worker copied and compared records and requested an 89,040-byte allocation. With the worker heap path enabled the guest sorted 50 unsigned integers. The live profile checks the comparator’s executable extent and digest before dispatching the sort. The next call was double-precision `ldexp` after 77,616 dispatches.

[Double ABI #66](https://github.com/coma8765/gta5-port-macos/pull/66) let the worker return from the decoder’s scaling, logarithm, exponential and power operations. The guest then reached an assertion. A generated instruction test reproduced an incorrect scalar add when the destination was the second source. [CPU #67](https://github.com/coma8765/gta5-port-macos/pull/67) corrected operand selection. The same regression passed, and the unmodified guest passed the assertion and reached a fused multiply-add after 77,634 dispatches. Master at `8133462` contains #55, #56 and #59. Updated #57 and the integration branch retain the two tested CPU counters.

[CPU #56](https://github.com/coma8765/gta5-port-macos/pull/56) batches checked VAESDEC rounds on Apple silicon. The generated `vector_test --bench-rounds` benchmark measured a median 46.89 ms scalar and 4.38 ms batched for 73,728 rounds across five pairs. [CPU #57](https://github.com/coma8765/gta5-port-macos/pull/57) handles the repeated-byte inflate loop. Both use scalar fallback, preserve the instruction budget and leave deadline polling to the instruction hook. Host load varies between private launches.

[CPU #68](https://github.com/coma8765/gta5-port-macos/pull/68) returned from the fused multiply-add. The next sort used the low 16 bits of stack records. After validating the second comparator, returning scalar sine and cosine, and mapping CPU-only memory on the worker stack, Launch reached 96,885 dispatches in 8.687 seconds. The parent still awaited the first worker. The eight-slice cap held. No queue submission was observed.

A separate qualified run sampled every eighth dispatch late in worker setup and recorded service intervals. After the allocator unlocked at dispatch 89,168, the worker repeated groups of three libc calls roughly every 22 ms. The deadline interrupted the decoder at a different instruction after 96,280 dispatches. The host was spending time executing guest code while the main thread waited for the join. The profiling changes and private traces are excluded from the PR.

Master at `921fc79` includes #57. Review on #58 now ties buffer updates to the exact live mapping, independent of the two driver queries. The guest can release its transient mount, query its worker identity and free a null pointer. Nonzero worker frees still require ownership. The scalar add also clears upper lanes for an aliased first operand.

The AppKit restart at `1f4bbfc` reached the worker deadline at 94,790 dispatches after the same 21 textures and 45 shaders. Release passed 97/97 CPU-enabled tests, including eight private read-only checks, 30/30 CPU-disabled tests and five generated AppKit frames. All six #58 review threads were resolved.

The worker requested 1,440,000 stereo frames at 48 kHz from a memory-backed Vorbis stream. The optional [decoder #70](https://github.com/coma8765/gta5-port-macos/pull/70) returned the requested count. A temporary in-memory comparison of the first 8,192 signed samples with the guest found 309 differences of one unit each. This is approximate. No audio playback is enabled. The [per-context stop #69](https://github.com/coma8765/gta5-port-macos/pull/69) checks the library entry and the saved context before executing the actual guest RET under the original budget. After two stereo streams the same worker reached a 2,667-frame mono stream at dispatch 114,803. The first two streams requested 5,760,000 and 10,944,000 bytes of output. No media or private trace is stored in Git.

At `7ebf259` the first worker completed three streams before decoder setup reached the 122,284 dispatch limit. Returning verified stream metadata from the bounded library let the guest complete **27 streams** in 77,813 dispatches. Only the worker that received the 16-byte callable can delete it. After the guest released that object and returned, the parent resumed and joined the next worker. The next allocation reached the 128 MiB direct-memory limit at 77,832 dispatches. The image remained unchanged. No GPU submission was reached.

The isolated worker pool gives CPU-only samples a separate 384 MiB range with on-demand backing. The 128 MiB original range and per-allocation bound remain. Static stream lengths suggested roughly 381 MiB after 64 KiB alignment. GPU-visible mappings from the worker pool are rejected. The qualified CLI completed **422 stream decodes and all 16 worker joins** in 88,192 dispatches and 9.648 seconds. The main guest thread requested sampler voice 77 at an additional stack depth of 64 bytes. No queue submission was reached.

[Worker setup #71](https://github.com/coma8765/gta5-port-macos/pull/71) and [memory #72](https://github.com/coma8765/gta5-port-macos/pull/72) were tested together with the additional 64-byte sampler depth. The AppKit restart confirmed all 422 decodes and 16 joins, then reached voice 77’s gain command. Release tests passed 100/100 with CPU support and 30/30 without it. The generated five-frame presentation smoke passed. The game has yet to submit any frames.

[Launch #73](https://github.com/coma8765/gta5-port-macos/pull/73) changes renewal timing after a slower run stopped at worker 14. Each checked texture release permits at most one new slice. After the first release the runtime waits for at least half of the time or dispatch budget to be consumed. A checked release or successful worker join may then use one pending renewal. The eight-slice cap, cancellation and deadlines remain. The private run at `4260374` took five slices and reached the mastering output after 88,446 dispatches. The silent NGS2 model accepted eight more PLAY events, including voices selected out of order. It validated a gain above unity for a submixer.

The parallel input test exercised three generated frames across two macOS windows, including cancelling with held keys. The capture regression checks queue identity on rejected reads. These tests establish neither live controller reads nor live graphics.

The next AppKit restart completed the mastering gain and sampler pitch updates, invoked the existing checked power calculation from main and cleared 1,700,688 bytes inside the live application allocation. After 99,962 dispatches in four slices (9.508 seconds), a nested call requested gain for sampler 86. All 16 joins and 422 stream decodes returned. Release passed 100/100 CPU-enabled including eight private checks and 30/30 CPU-disabled, plus the generated presentation smoke. The private image was unchanged. No live submission or controller read was observed.

### Parent state initialization after #78

Master `513dee8` matches the tree of the combined worker, display and capture branch. All 100 Release tests passed on that tree, including eight private preparation checks. The private run sometimes exhausted its last slice in a CPU loop after all 16 joins. Scheduling one unused texture renewal at the parent’s checked state-clear return keeps the eight-slice cap and the same dispatch, deadline and cancellation checks. Repeating the clear cannot renew it again.

The AppKit restart reached the next guest copy after nine additional calls at the nested sampler site. The CLI then verified two stack-to-application copies of 35,158 and 159,760 bytes with three nested submixer gain calls between them. A repeated mount of the same transient slot returned busy, and the guest proceeded through path formatting and the missing-file check. At dispatch 99,998 it requested a zero-fill of the second record. No host save was opened.

The guest cleared that record, copied 200 bytes of its own defaults into it and set the virtual pad light bar. It returned from the system splash release and clock reads. At 100,014 dispatches the guest had read one neutral pad sample. Its controller information query returned before the save-dialog poll at 100,016 dispatches. The pad stays session-local and no keys are synthesized. The next qualified run returned from the dialog poll and stopped at sceAgcDcbResetQueue after 100,026 dispatches. No submission or frame was observed.

The guest then recorded a queue reset and flip request in its own command buffer. With #79 present, a qualified run reached sceAgcDcbSetCxRegistersIndirect at dispatch 100,030. Recording the flip did not submit or present a frame.
The first shader bind emitted CX and SH indirect register commands, patched both addresses, copied both guest register lists and updated both counts. A qualified run stopped at sceAgcCreatePrimState after 100,046 dispatches in five slices. No submission was reached.
Primitive-state setup, the initial null-PS interpolant mapping and the direct SH range reservation returned. The guest obtained the packet payload pointer and requested a 72-byte pixel shader register copy at dispatch 100,070. The first submission remains pending.
The guest bound the pixel shader, consumed its semantic mapping and appended three context pairs. It reserved a second SH range, cleared three update records and entered the game callback. A qualified launch returned from the callback sampler block and PLAY commands, reaching __cxa_guard_acquire after 100,156 dispatches. This confirms the callback is running. Audio output and graphics submission remain unverified.
The guest constructed twelve records under the local static guard and released it. The observed rand helpers use one session-owned sequence. The guest continued through single-precision sine and cosine calls before stopping on a register-form VFMADD213SD at 101,792 dispatches. The source remained unchanged. No submitted command stream or frame was observed.

With the scalar double FMA and register multiply fixes, the qualified private run returned the configured sampler gain and accepted the guest’s two motor bytes on the session pad. All 16 workers joined. The update reached a 36-byte copy from application storage at 101,866 dispatches. The source remained unchanged. All 15 targeted tests and 14 qualification controls passed. GPU submission remains unobserved.

On master `79278dd` plus the update continuation, the guest copied its 36-byte state record out and back, adjusted mixer and sampler gains, and configured voices 91 through 125. At 102,332 dispatches it requested a 16-byte stack-to-buffer transfer from the graphics callback. The private image stayed unchanged. All 15 targeted tests and 14 controls passed. The transfer is upstream of submission and provides no frame evidence.

The checked stack-backed graphics transfers advanced execution to a 768-byte upload into the stream allocation. With the linked record pool and stream cursor validated, the private run reached a 1,456-byte application-to-buffer request at 104,942 dispatches. All 15 targeted tests and 14 launch controls passed. The source remained unchanged. No GPU submission was observed.

Four application-backed transfers and three AGC event packets returned. The guest built a 37-word synchronization sequence on its stack, copied 148 bytes into the live command buffer, advanced the cursor and patched the write, wait and release addresses. The qualified run stopped at the label acquire call after 104,974 dispatches. The image remained unchanged. All 100 Release tests passed through scratch construction. The relocation build passed 15 targeted tests and 14 launch controls. No submission or displayed frame was observed.

The label and global acquire calls returned, followed by ten viewport register pairs and a second synchronization sequence. The guest registered all 62 embedded programs and continued when optional driver resource registration was unavailable. The next private stop was a 256-bit VMOVUPD load at 105,138 dispatches. All 16 targeted tests and 14 controls passed. GPU submission remains unobserved.

With the packed move fix from #104, the guest recorded a direct shader data upload, six shader register runs and a compute dispatch in its command buffer. Two qualified launches reached the next one-pair context copy at 105,504 dispatches with the source unchanged. The combined Release suite passed 100/100. This verifies command recording only. No GPU submission, compute execution or frame was observed.

The guest appended two state pairs, switched pixel shaders, obtained the resource payload and completed both triangle setup paths. It wrote 16 color-target pairs and used the shorter synchronization sequence. The combined launch with #104 and #108 stopped at another state callback at 105,620 dispatches. All 16 targeted tests and 14 controls passed. The source was unchanged. There is still no submitted command buffer or displayed frame.

[Graphics #79](https://github.com/coma8765/gta5-port-macos/pull/79) verifies the single-DCB import and its callers in the pinned image. A valid capture requires a live call, intact stack and import slot, and a bounded GPU-readable command range. Generated regressions cover capture and rejection. The static import alone gives no evidence of rendering. Do not treat the synthetic 32×32 display harness as a decoder for tiled guest buffers.

## Automatic launch on the integrated platform

Master at `d0a5811` contains the application services, upload checks and #42 window. The branch integration checklist below records the earlier sequence. Do not replay those patches.

| Qualified run | Observed behavior |
| --- | --- |
| Release master, texture upload | All 97 tests passed. The guest returned from 919 main services and stopped before freeing the pixels. The source digest matched. |
| Runtime `902e274` with the AppKit change from `05d02eb`, automatic launch via CLI | The guest freed the pixels and reached a new 565,184-byte allocation request. The run took 56,338 dispatches and 3.300 seconds. The source digest matched. The new call was initially unverified. |
| AppKit with the same changes | Stop cancelled the worker before guest dispatch and the restarted worker reached the same allocation request. This covers startup cancellation only. |
| [Runtime #47](https://github.com/coma8765/gta5-port-macos/pull/47) through `443c30b` with [AppKit #48](https://github.com/coma8765/gta5-port-macos/pull/48) | The CLI and restarted app both confirmed texture source release and 12 subsequent automatic libc returns, with 933 services in main. Both reached the deadline in a later resource decode. |
| With [CPU #49](https://github.com/coma8765/gta5-port-macos/pull/49) at `ab6b0de` | The same service count reached the 65,536-dispatch limit in 4.454 seconds. Timing varies across runs. |
| With launch-only batching at `12ef60e` and the CPU change | All 97 CPU-enabled tests passed, including 8 private checks. All 30 tests in the separate CPU-disabled build had also passed. The guest returned through 940 main services, including 19 automatic libc calls. It reached an indirect allocator request for 15,110 bytes in 61,719 dispatches and 4.814 seconds. |
| AppKit launch with runtime `2381ca3` and CPU `ab6b0de` | All 97 tests passed again. The app acknowledged cancellation before guest dispatch, restarted and reached 948 main-service returns. The indirect allocation returned. The decoder then requested a resize of an existing buffer to 16,384 bytes. The worker reported an unverified service boundary after 61,739 dispatches in 4.769 seconds. |
| Runtime `7b01392` and CPU `ab6b0de` | All 97 Release tests passed with the resize checks. One worker failed qualification before dispatch. The qualified CLI retry and AppKit restart hit the deadline after 933 main services at 59,830 and 52,321 dispatches respectively. Both preserved the source digest. The guest resize return remains unverified. |

### Resource decode profile

The integrated baseline at `1a47f36` returned from the 16 KiB resize and requested 32 KiB at the same call site. Temporary local instrumentation sampled every eighth dispatch and each service trap. The main concentration of samples was a forward byte-copy loop during inflation. The table compares two completed profiles, measured from the start of the five-second budget. Other attempts timed out in this phase, including one with the optimization.

| Guest phase | Baseline | [CPU #50](https://github.com/coma8765/gta5-port-macos/pull/50) with [runtime #51](https://github.com/coma8765/gta5-port-macos/pull/51) through `c704b30` |
| --- | ---: | ---: |
| Source release after first texture | 2.315 s | 2.214 s |
| Later inflate phase, between the samples at 933 and 934 main returns | 2.287 s | 1.093 s |
| Dispatches at the 16 KiB resize request | 61,739 | 38,418 |

The CPU path recognizes immutable instructions, checks data spans and reproduces forward overlap. The launch schedule uses existing single-context batches earlier. Both changes contributed to the integrated comparison. For a controlled CPU comparison, build Release with #50 and run `build/vector_test --bench-copy` alone. Five alternating pairs of 4,227,072-byte generated workloads produced median times of 613.56 ms scalar and 38.40 ms batched. The recorded registers and final memory matched across 3,874 dispatches per run. This measurement applies only to that copy loop.

The instrumented launch continued through the growing buffer to a code-length table fill. With instrumentation removed, runtime `3d0d556` and CPU `21701b8` then completed those fills and reached another 512 KiB direct allocation request in 39,796 dispatches and 3.766 seconds. The source digest matched.

[Repeated texture support in #52](https://github.com/coma8765/gta5-port-macos/pull/52) reuses the direct memory model. The first two attempts at `52be6f7` reached the deadline during decoding. With user-initiated scheduling active at `ef0c860`, a qualified run confirmed the second upload. The guest returned from all 256 row copies and freed the source after verification. The next request used the same allocator callback with a different size. This run took 3.751 seconds and 40,320 dispatches. Host load varies, so this does not establish the scheduling change as the cause.

At `4a7d8e1` the registered callback accepted a variable request after checking its saved size and load chain. The CLI hit the earlier deadline. The integrated AppKit run at `6e056aa` acknowledged cancellation before guest dispatch and restarted. It completed **four verified texture uploads** including 1,792 rows across the three subsequent textures. The guest reached the PNG Paeth filter before the deadline, after 53,252 dispatches and 4,105 main returns. The source digest matched. All 97 CPU-enabled tests passed. The separate CPU-disabled run passed 30 tests.

[CPU #53](https://github.com/coma8765/gta5-port-macos/pull/53) adds checked Paeth filtering. The optional `build/vector_test --bench-paeth` measured 402.83 ms scalar and 42.08 ms batched over five pairs of 524,284-byte generated scanlines. Output matched an independent predictor and the scalar implementation. Tests cover aliasing, changed instructions, partial budgets, helper checkpoints and a fault. The combined build at `f75dbb9` passed all 97 tests.

The median sampled dispatch in the first image's Paeth helper region fell from 208.9 to 40.2 microseconds across two profiles with 165 samples each. The later run also took longer in other regions. It reached the first texture release in 3.730 seconds and entered the next inflate phase at 4.104 seconds. Both uninstrumented and sampled launches can still exhaust the deadline inside inflate. The faster individual loops do not establish sustained execution.

The final uninstrumented AppKit restart at `f75dbb9` completed the initial upload and a second upload with 256 verified rows. It stopped in a subsequent inflate phase at the deadline after 42,264 dispatches. The source digest matched. The best earlier AppKit run completed four uploads. Neither result qualifies a frame.

Review fixes for [#54](https://github.com/coma8765/gta5-port-macos/pull/54) were tested together at `1bf1368`. Generated tests confirmed a valid main return after a final dynamic fill, rejection of corrupt texture data on restart and one Paeth deadline poll at each of the three tested quanta. Release passed 97/97 tests with CPU support and 30/30 without it. AppKit presented five generated frames.

On the same build, AppKit acknowledged Stop before guest dispatch and restarted. The qualified guest completed two uploads, including 256 rows on the second, and reached 1,519 main service returns. The restart probe exited unsuccessfully at the deadline. The image digest matched.

These attempts reported `not_reached` for graphics and produced no submission file. Retain the five-second and 65,536-dispatch safeguards. Continue from the latest qualified operation. Capture only checked guest submissions and wait for an observed controller read before connecting the focused keyboard to that call.

## Historical status after #40

Snapshot of [master at 63687e6](https://github.com/coma8765/gta5-port-macos/commit/63687e62117ab2168ae830a4dd5bb0c887726d9d49845d17d5ef0b558f026595), 14 December 2026. **The next task is to verify the complete texture upload on the rebased application-services branch.** A texture in memory is still several steps away from a displayed game frame.

| Revision | Evidence | Remaining boundary |
| --- | --- | --- |
| Merged [#38](https://github.com/coma8765/gta5-port-macos/pull/38) | [The recorded run](../ps5-macos-platform/STEP5D.md) initialized UserService at priority 700 and returned from six services in main across 15,380 total dispatches | The guest stopped at `scePadInit`. Real-time performance remains unqualified |
| Merged [#37](https://github.com/coma8765/gta5-port-macos/pull/37) and [#39](https://github.com/coma8765/gta5-port-macos/pull/39) | Generated V exercises buffer registration and ordered flips. The bridge captures a submission attempt and supports offline diagnostics | No verified submission site for the running game |
| Draft [#41](https://github.com/coma8765/gta5-port-macos/pull/41) at `b8b34cf` | Includes the service inventory, offline models, image decoding, [#43](https://github.com/coma8765/gta5-port-macos/pull/43) CPU cache and [#44](https://github.com/coma8765/gta5-port-macos/pull/44) texture mapping | The map checkpoint stops before the first row copy. The branch now includes master through #40 |
| [#45](https://github.com/coma8765/gta5-port-macos/pull/45) on `platform/texture-layout` | Reports 540 row copies and a stop before the source pixel allocation is freed | Merged into the texture branch after #44 landed. Upload is absent from the #41 revision above |
| Draft [#42](https://github.com/coma8765/gta5-port-macos/pull/42) | Focused controller input and a Metal window for checked frame snapshots | Rebase and test against the integrated runtime. Guest presentation remains unverified |

### Compare the same profile

| Profile | Deferred slots out of 406 | How to interpret the count |
| --- | ---: | --- |
| VideoOut, fixed inventory baseline | 396 | The #41 inventory identifies eight callable bindings and two bound diagnostic stops among the other ten slots |
| UserService, latest merged startup mode | 395 | [Preparation checks](../../../../tests/integration/live.py) include the UserService binding |
| Texture layout, map and upload, branch evidence | 342 | Expected by the branch preparation tests. A bound slot may still stop, and one service may run many times |

Use `profile(Through::video_out)` for the stable comparison in the [live profile](../../../../experiments/live/profile.hpp). The default [static probe](../../../../tests/integration/live_plan.cpp) selects a different profile. Keep the 396-identity baseline across 17 modules for ownership. Report each later profile separately. Static imports give no execution order.

## 1. Integrate the current branches

1. **Restore upload on #41.** Check whether `--execute-texture-upload` and the row tests already exist. If absent, apply the #45 changes in order, `ae592e4` then `9eab3b5`, or their equivalent. The incremental diff from `4c58a2fc` to `9eab3b5` applied cleanly in a temporary index on `b8b34cf`. Avoid importing a second copy of the layout work.
2. **Check the rebase.** Revision `b8b34cf` includes the #39 graphics bridge and the #40 plan. Confirm that service profiles, counters, graphics-site registration, origin and diagnostics still work together. Test `--capture-submission` alongside the new modes. An attempted capture before a verified site must report `not_reached` and create no file.
3. **Verify the combined commit.** Run both Release configurations using the checks in section 4. With CPU enabled run `runtime.live_texture` and the generated service tests. Check the final pixel, last padding byte and unreadable source and destination. Repeat the inventory using the [#41 procedure](https://github.com/coma8765/gta5-port-macos/blob/b8b34cf72abfb0cf7d759c3b604062b6dca6f73ae248cc2d4d625cbeb6188d12/tools/inventory.md). Exercise PS5S diagnostics and PS5G replay with CPU disabled. Record skipped prerequisites explicitly.
4. **Reproduce the private stops in order.** After qualification, run the existing UserService checkpoint, then texture layout, map and upload separately with no concurrent builds. Verify GPU visibility and 832-pixel pitch. Compare each row’s 3,200 RGBA8 bytes with its source and check all 128 padding bytes for zero. Preserve the five-second and 65,536-dispatch limits per attempt. Report the last verified boundary on timeout. Keep results tied to the tested revision and cache configuration.
5. **Continue after upload.** Validate the guest release of the source allocation while retaining the mapped texture. Check ownership and lifetime with a generated fixture. Resume to the next observed call, fault or submission. Assign that evidence to the relevant owner. No draw order is assumed.
6. **Integrate #42 separately.** Input and display tests can run in parallel. The old #42 head conflicts with rebased #41. Replay only the interaction changes from `484450cd..c1cd15b` on the updated base. The isolated diff applied cleanly after the upload patch in a temporary index. Build and test that combination before merging. Verify focus loss, key release, close and reopen, linear and tiled frame conversion, invalid ranges, and presentation confirmation. Keep offline sample and replay controls usable.

### Inventory contract

- Emit deterministic JSON plus a CSV view grouped by module. Record build revision, profile, source digest locally, importer, slot, module/library identity, ABI, version, kind, raw symbol, NID, verified name if known, evidence, policy and owner. Preserve the original identifier even when a name is known.
- Resolve both expanded and compact preflight reports, including index zero. Count slots and distinct identities separately. Preserve repeated slots. Flag conflicting providers, ambiguous names and unmatched versions. Never choose by title ID, slot order or NID alone.
- Keep callable coverage, observed calls and verified returns separate. Report per-family totals and changes since the preceding run. Log dynamically discovered identities separately until reconciled. Store private reports and mappings outside Git. Commit the generator and original fixtures only.

**Acceptance**

Repeated scans of the same input and build agree, execute zero guest instructions and preserve the source digest. Reconcile all 406 lazy slots in the pinned profile. Synthetic tests cover duplicate slots, missing names, compact reports and two incompatible versions of one NID. Fail on unclassified slots or competing handlers.

## 2. Give every import a stub policy

Generate one registry entry per qualified identity and reuse it across matching slots. Preserve the existing deferred trap path for unknown calls. Generate no callable signature from a hash. The registry should select the most complete tested behavior available for the current profile.

| Policy | When to use it | Required behavior |
| --- | --- | --- |
| Diagnostic stop | Default for every unknown identity, signature, configuration or effect | Capture module, symbol, caller PC, slot and reason. Stop before mutation or guest return. Keep unresolved slots deferred and preserve existing bound diagnostic traps. |
| Error stub | The ABI and a specific unsupported or unavailable result are established | Return the documented status for that input only. Test the guest error branch and output memory. |
| Successful stub | The supported operation is provably effect-free for the observed inputs | Validate all arguments, return the established value and test the caller's next operation. |
| Session model | The caller needs state, output data or a resource | Implement the smallest coherent behavior with checked memory, ownership, lifetime, failure and teardown. Label modeled assumptions. |
| Implemented service | The supported contract and its edge cases have independent evidence | Replace the stub behind the same identity and rerun its caller and isolation tests. |

Use stubs wherever these criteria allow. A no-op success is inappropriate for allocations, locks, file writes, GPU completion, presentation or user identity. Never create a handle without backing state or report work that did not complete. Unknown input variants still stop. Keep eager data relocations on the loader's existing validation path.

**Acceptance**

Every deferred identity has a diagnostic fallback. Callable entries require an explicit signature, evidence, allowed inputs, return convention, side effects and tests. A summary must distinguish “396 policies assigned” from “396 calls implemented.” Reject accidental duplicate registrations and trap collisions. Preserve existing trap IDs, budgets and opt-in startup modes.

## 3. Divide the backlog among seven owners

Use a separate branch, worktree, test fixtures and build directory per owner. Counts are the #36 snapshot. Recompute them when changing profiles. Split large families into reviewable PRs by behavior.

| Owner | Deferred slots | Scope and first independent deliverable |
| --- | ---: | --- |
| Integration | — | Own registry composition, trap allocation, session dispatch, live profiles, CLI/UI modes, shared CMake and the bounded run. Verify #45 on the rebased #41 branch. Publish per-profile results. |
| System | 10 | UserService 2, SystemService 4, GameIntent 2, Sysmodule 1, RTC 1. Preserve the priority-700 return and verify restart isolation across the new profiles. |
| libc and kernel | 83 | libc 67, kernel 16. Verify the post-upload release, mapped texture lifetime and unchanged memory on failed copies. |
| AGC | 210 | Classify library entry points separately from GPU packets. Build generated command/state fixtures and reject unknown operations at the exact offset. |
| Driver and display | 45 | AGC driver 43, VideoOut 2. Reuse the merged display queue. Check slot reuse, ownership and matching fences before adapting a real flip. |
| Audio and input | 24 | NGS2 14, AudioOut 4, Pad 6. Reconcile #41 Pad state with #42 focus changes. Test invalid handles, silent audio behavior and teardown. |
| Data and dialogs | 24 | UniversalDataSystem 12, SaveData 8, SaveDataDialog 3, CommonDialog 1. Start with isolated temporary storage and verified offline outcomes. Preserve real saves. |

Each subsystem owns its files under `src/services/` or `src/gpu/` and its own tests. Hand the integrator a descriptor, handler, evidence and generated fixture. Only the integrator edits shared routing in `src/runtime/session.*`, `src/runtime/dt_init.cpp`, `experiments/live/profile.hpp` and `experiments/live/start.cpp`. Coordinate any temporary ownership transfer explicitly. With fewer agents, prioritize integration and the owner of the observed blocker. Queue the remaining families.

## 4. Activate and verify one boundary at a time

1. Select the first observed stop. Match the full typed provider, call site, argument registers, guest ranges and return frame. Keep image-specific observations in the experiment or tests.
2. Run generated success, unsupported input, wrong binding, malformed memory, cancellation, budget exhaustion and restart cases. Verify registers, output bytes, guard bytes and session state. Rejected calls must have no unintended effects.
3. Enable the reviewed handler in an opt-in profile. Resume through the guest return under the original deadline and dispatch budget. Preserve the previous profile for comparison. On mismatch disable that activation and retain the failing event.
4. Test the merged candidate in separate [Release builds](../../../../README.md#build-and-test) with CPU on and off. Record passed, failed and skipped tests. Include existing generated startup and replay regressions. The integrator alone performs qualified private runs with read-only input and checks the digest after teardown.
5. Publish the observed return, next stop, remaining counts and evidence limits in the PR. Prioritize that next stop across the parallel backlog. Keep performance qualification separate from startup progress.

**Acceptance per activation**

The expected result is consumed by guest code, previously verified milestones still pass, and the next event is reproducible. A diagnostic stub earns inventory coverage only.

## 5. Hand off to graphics

Use the merged [graphics submission bridge](../../../../experiments/gpu/README.md#graphics-submission-bridge). Establish the import, trap, return PC and argument layout before registering a live site. Preserve a complete submission attempt as PS5S even if decoding fails. PS5G records retired generated draws. Keep all private captures local.

At the first real submission, record the queue, caller, resource ranges and versions. Check whether the current format can represent them faithfully. Extend and version it if required. Replay offscreen and reduce the first failing packet, shader or resource lookup to a generated regression. Then trace a fresh draw through the registered display buffer, matching flip, completion and confirmed presentation. Only that final chain establishes a live frame.

Keep [direct Metal](../../../../experiments/gpu/compare/README.md) for the current workload. Repeat the comparison when real workloads, larger targets or asynchronous frames justify it. Report capture, replay, live presentation and sustained performance separately. The live milestone requires a running guest's own draw to reach the window through a verified flip.
