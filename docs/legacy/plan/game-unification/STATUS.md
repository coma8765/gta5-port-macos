# Shared runtime migration

> **Migration snapshot.** See [project status](../../../STATUS.md) for later
> results and [inspection](../../../testing/INSPECTION.md) for current commands.

This is the first implementation of the [unification plan](PLAN.md). The two generated native guests exercise startup and service return. The two commercial titles still need a shared route to interactive play.

## Reproduce the static comparison

Build `ps5_inventory_probe` with the macOS runtime enabled. Supply a supported image or an application directory containing the matching executable and metadata.

```sh
python3 -B tools/inventory_compare.py --probe build/ps5_inventory_probe "$SOURCE"
```

Keep the source unchanged while the probe runs. It compares bare preflight, the exact realtime headless-audio registry, and the subset of that registry requested by the application. A missing dependency, duplicate candidate or wrong ABI still blocks selection. The live compatibility launcher retains exact matching.

The report separates raw entry relocation counts from binding decisions across mapped modules. For large ordinary tables, add `compact_relative_count` to the sum of decision counts to account for every planned record. Compact entries have no individual binding decision and the count does not prove execution.

The `native_imports` diagnostic counts referenced undefined symbol indices once each. It resolves the library and module IDs in scoped names independently, including single-character IDs beyond A–Z. It compares dependency, module, library, version words, ABI, symbol identifier and kind. An exact catalog match supplies no binding authority. The diagnostic separates missing identifiers, incompatible metadata and ambiguous offers.

A successful inspection can report a blocked launch. Null decision counts mean planning stopped early. No static result establishes GPU completion, presentation or input.

## What works and what remains

| Stage | Implemented and exercised | Remaining acceptance work |
|---|---|---|
| U0 | Compare link decisions and count large relocation tables without materializing every write. Read executable modules in chunks of at most 64 MiB within a 256 MiB preflight budget. | Complete the inventory of fixed launch and shader assumptions. |
| U1 | Validate initializer ownership and ordering. Two generated layouts call the same native service, return into guest code and execute guest-owned initialization once. | Remove the single-module and fixed entry-prefix assumptions from shared native startup. |
| U2 | Both launchers use session-owned wait queues, dispatch cancellation and callback return checks. Generated guests cover timed waits, destructors, join, restart isolation and nested callback restore. | Checkpoints still require a compatible scoped guest and backend. Serialized pad handoffs cannot be archived. |
| U3 | Check generic flip requests against registration. Exercise third-slot and offscreen writer selection, stale registrations and alias rejection. | Carry authoritative registration through the versioned worker channel. Render the selected writer even when another attachment is last. Qualify compute-only and clear-only submissions. |
| U4 | With `--experimental-realtime DIR --shader-requests NEW_DIR` an absent index can use an external compiler. The request directory must be fresh. Malformed indexes still fail. | Supply the compiler process, test cold and warm parity across games, and resolve guest-address reuse and the lighting workaround. |
| U5 | Interactive input is neutral on cancellation. Only explicit `--realtime-gameplay` uses the Animal Well menu hashes and scripted Cross input. | Prove visible interactive restarts on the shared UI. |
| U6–U7 | The previous compatibility path and its golden hashes remain available. | Remove the remaining title assumptions and run the full cold, warm and A → B → A checks. |

## Shared startup providers

Both launchers request the [provider catalog](../../../../experiments/live/provider_catalog.hpp) with the services and storage they can install. The staged launcher keeps its exact dependency contract and fixed trap addresses. Session services add independent library IDs, callbacks, offline policies and optional libc object backing. Both layouts require the same exact module and library versions, ABI, NID and symbol kind. Functions use the guest System V AMD64 convention. Data has no calling convention. Duplicate exact matches block planning.

The static startup probe always uses session capabilities. It reports rejected eager imports and deferred lazy slots before execution. Compare two local inventories with the following commands.

```sh
build/ps5_inventory_probe --startup "$SOURCE"
python3 -B tests/provider_inventories.py build/ps5_inventory_probe "$ANIMAL_WELL" "$PATHLESS"
```

The optional test needs the original Animal Well input and the patched The Pathless modules with application metadata. It reads the coverage CSV only in the test and compares shared identities across both inputs. Keep reports and inputs local. The interactive coverage columns measure the fixed trap layout separately.

Both launchers build a [session registry](../../../../src/runtime/service_registry.hpp) from resolved function bindings. It handles random numbers, string comparison and copying, wide string formatting and copying, counter queries, splash and system status, game intent initialization and AGC size queries. Mutable provider state commits after return validation. Guest output buffers retain the individual service's checked write semantics.

The registry also dispatches [heap operations](../../../../src/services/allocation.hpp) and reads thread identity from the active guest TLS self-pointer. These calls retain their order. Guest allocator callbacks take precedence when installed. Both launchers validate relocated data slots and targets through guest memory. C++ guards and mutexes share object handling while the scheduler determines whether a contended thread can wait.

Both launchers resolve [sleep and event queue waits](../../../../src/runtime/kernel_wait.hpp) as ordered imports. Guest deadlines follow the same clock as the process counter. Host cancellation and execution limits remain independent. A serialized handoff can resume its current timed import but cannot run another guest to satisfy an indefinite wait. Both launchers use the same slot-bound C++ mutex tokens and identify the owner by guest FS.

Heap checkpoints store alignment with each live block. Throwing allocation still stops on exhaustion because guest exception unwinding is unavailable.

The registry keeps [NGS2 calls](../../../../src/runtime/audio_provider.hpp) ordered. Both launchers validate guest render destinations and advance voices once per successful 256-frame grain, including renders with multiple outputs. The scoped launcher releases explicit workspace state on final module unload. Staged creation retains its allocation checks. The optional [Core Audio sink](../../../../src/services/audio_sink.hpp) consumes stereo PCM on a separate playback cursor. Silent sessions need no host device.

The staged launcher accepts independent registered calls in any order within an adjacent group. It still checks caller frames and live slots. Other operations retain their existing dispatch and stage boundaries. The generated native boundary test reverses the registration order for frequency and status. The registry test exercises both catalogs, failed calls and isolated sessions.

### Adaptation and limits

The [AnyPS5 guest module builder](https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/relinker/relinker/src/guest/GuestModuleBuilder.cpp#L297-L359) uses references in both relocation tables and the declaring module to select providers. Here the loader also checks the local library ID, export kind, ABI and version. Nested native images supply metadata only. The loader does not execute their code.

* The extended provider reconstructs 20 guest libc objects with checked stream buffers, RTTI, vtable offsets and stop sites. The kernel guard remains a separate provider. Initialization of C++ stream and locale state and execution of vtable callbacks remain open.
* Three libc operations use session-owned read-only streams. Four [web API accessors](https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceNpCppWebApi/Export.cpp#L7662-L7680) read existing guest models offline. The exception personality, pure virtual call, exception rethrow helper and longjmp have explicit stop policies.
* The loader qualified 12 dependencies with only lazy function references and three unused declarations. These 15 policies offer no exports. An eager use, a mismatched version or a reference to an unused module fails preflight. A first call to an unresolved lazy import stops execution.

The scoped launcher tracks load counts for 17 optional public modules. It gates voice-chat setup and teardown, Trophy2 lifecycle, error-dialog initialization, session signaling initialization and inactive streaming queries on the corresponding module. Final unload clears those service states. It opens no audio devices, delivers no unlock events, displays no error UI and opens no network connections.

The scoped GameUpdate service tracks up to eight simultaneous requests. Offline checks report no available title or add-on updates. The NP Manager provider models signed-out queries.

The session NP Manager accepts eight state callbacks and one reachability callback. Each registration queues one initial event. On `sceNpCheckCallback`, the polling guest thread delivers signed-out events in slot order, then checks for an unavailable reachability event. State registrations made during delivery wait for another poll. Unregistering before the poll cancels pending delivery. The provider stays offline.

The scoped Json2 provider supports nine allocator, parameter and initializer lifecycle imports after module load. Its guest-only allocator table stops on pure virtual calls. Parsing, default values and allocator callbacks remain unsupported.

The scoped catalog additionally supplies 24 offline operations across Net, SSL, HTTP, HTTP/2 and NP Web API 2. CppWebApi initialization uses an opaque guest token and supplies no host arena or callbacks. These offline stubs keep per-session handles for pools, contexts and templates. Push registration assigns IDs without retaining callbacks. Push context creation reports unavailable. They never open sockets or send data. They provide no transport, TLS or remote response handling. Share initialization and feature toggles are offline no-ops after module load. SaveData initialization and transaction handles are session-local. Mounts and persistent storage are unsupported here.

### Shared live session

Select the same session for a supported image or application directory.

```sh
build/ps5_live "$SOURCE" --execute-session --extended-mappings --scoped-seconds 1800
ctest --test-dir build -R '^runtime[.]session_launch$' --output-on-failure
python3 -B tests/runtime/session_submissions.py build/ps5_live "$ANIMAL_WELL" "$PATHLESS"
```

The session uses the typed loader, entry-owned initialization, shared scheduler and session providers. The loader still verifies the supported CRT instruction shapes. Dispatch checks live relocations and executable continuations without comparing the service sequence or caller against a recording. The generated test varies import slots, direct and indirect CRT calls, callback registrations and worker creation. Both guests resume execution and stop at an intentionally unresolved import.

By default the session continues through supported submissions and reports unsupported execution as a failure. For a headless diagnostic add `--stop-after-first-submission`. Exit zero with `submission_ready` means the runtime validated and copied the first guest command range. It stops before packet execution, retirement or presentation. A failed import or invalid submission returns nonzero. The diagnostic excludes checkpoints, capture output and windows. The older `--execute-scoped` spelling selects the same session. Use `--execute-launch` for guarded compatibility comparisons. Path-only launch and `--auto` use the common session for both packages and directories.

With `--validate-runtime`, the first-submission stop reports CPU counters at sequence zero. A positive fourth field after `ARM_NATIVE` confirms generated ARM64 execution. The eighth field counts instructions retired by checked FEX. The backend name alone cannot distinguish them. The opt-in test prints these totals when available. Use a trusted program built from the guest's immutable executable segments. Including runtime stubs from a different launch configuration can invalidate the entire program.

The session supports up to 1,024 live virtual reservations without increasing the mapping byte budget. Checkpoints keep the original 256 entries and count, followed by extra live entries when needed. A pending join sleeps until its claimed worker exits and completes its destructors.

### Bounded scoped startup

Run the Release build on a supported application tree with the same backend qualification as the existing live launcher.

```sh
build/ps5_live "$SOURCE" --execute-scoped
```

This diagnostic starts the main guest thread, validates the entry-owned initializer and maps TLS. The [AnyPS5 application heap](https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libc/src/ApplicationHeap.cpp#L182-L220) informs the process-parameter path. The launcher checks replacement tables against the relocated image and runs callbacks in the guest. It tracks virtual reservations and direct allocations separately. Checked fixed direct mappings share a cumulative 1.5 GiB limit across individual and batch requests (3 GiB with `--extended-mappings`). Temporary fills remain limited to 128 MiB. Full CPU and GPU read/write permissions allow shared access. The diagnostic records the first rejected direct mapping’s protection, size and status. POSIX and kernel mutex calls share session state. String length scans read up to 4,096 bytes or UTF-16 units. Character classification covers ASCII.

The scoped run defaults to 360 seconds of wall time. The independent 100-million-tick dispatch budget resets after each completed surface flip. For a longer startup trace, use `--execute-scoped --scoped-seconds 900`. This option accepts a single whole number from 1 through 1800 with no sign or leading zeros. An explicit `--menu-probe-flips` permits up to 5400 seconds. Each execution pass, including a checkpoint retry, gets its own deadline. The dispatch and frame budgets stay unchanged. Cancellation remains available. The result reports service calls and the stop reason. For the most recent complete window of 4,096 validated import calls, it also reports the busiest return address and its frequency. Repeated calls alone do not establish a stall. A nonzero exit is expected at an unsupported operation. The scoped launcher offers a small set of AnyPS5-derived libc, kernel and real-time clock adapters after registering primary providers. Only missing functions with matching module, library and ABI identities qualify. A failure in a registered provider never triggers a retry through an adapter. The result counts completed fallback calls separately. Threads share the key registry and have independent values. A diagnostic stop does not run guest thread destructors. Unrecognized calls still stop at their first use.

For diagnostics on slow hosts, `--execute-scoped --guest-clock-divisor 4` advances guest time by one second for every four host seconds. The divisor accepts a single decimal integer from 1 through 32 without a sign or leading zeros. The default is 1. Larger values slow guest counters, sleeps, timeouts, audio timing, vblank and GPU timestamp labels together. Host cancellation, profiling and `--scoped-seconds` still use real host time. Checkpoint saving, loading and observation require divisor 1. Record the divisor when comparing traces because this setting changes how much guest work fits before a guest deadline.

For PlayGo the scoped catalog uses module version 256 and library version 1. The local-install adapter follows [AnyPS5's no-metadata rules](https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libScePlayGo/Export.cpp). It rejects package chunk metadata, treats chunk IDs 0 through 999 as local when metadata is absent, and never performs downloads. This compatibility behavior does not verify that every asset is present.

The scoped AppContent provider supports the modern initialization contract and one empty guest-only temporary mount. Path metadata for its root is available after mounting. No host directory is created.

Both launchers use [GuestFiles](../../../../src/services/guest_files.hpp) for read-only access to `/app0/`. The registry resolves ordered file calls separately from reorderable startup calls. A session borrows one content tree and owns its descriptor, stream and inode tables. APR uses that same tree, cancellation token and inode table while retaining its ABI-specific resource IDs. The staged launcher's verified offline save probes still take precedence. The `content_parity` test exercises guest I/O against matching generated packages and directories and verifies that both sources remain unchanged.

File adapters open regular files and enumerate directories. Directory cursors count entries in a per-handle snapshot. Guest records use the same session inode numbers as stat. The libc stream adapter accepts `r` and `rb` and limits individual transfers to 1 MiB. The primary `fread`, `ftell` and `fclose` handlers select the stream owner before I/O. The guest receives an opaque token and no host file pointer. Write-mode opens and directory or file mutations return EROFS. No guest request changes the source tree. APR path resolution shares file metadata with ordinary stat calls. It returns stable per-session IDs for regular files under `/app0/` and reports failures through a guest errno slot. Other file adapters do not yet propagate errno. The scoped AMPR adapter records native file reads in guest buffers. APR snapshots up to 1 MiB of commands. The aggregate synchronous read limit per submission is 64 MiB for ordinary, explicit extended and legacy checkpoint sessions, 256 MiB with `--large-mappings`, and 16 GiB inclusive for automatic launches including native checkpoints. Each encoded read remains limited to 4 GiB. Requested bytes include EOF padding. APR rejects over-budget submissions before I/O and stages reads above 64 MiB in 4 MiB source chunks before a single checked guest write. Wait returns the recorded completion status. Completion events are delivered to session-owned queues in stream order. Other command types stop before submission. Empty queues support zero-time polls. An indefinite wait parks the guest thread until an event is ready or the queue is destroyed. If no thread can make progress the session stops explicitly.

The scoped thread attribute services retain validated requests within a session. The kernel and POSIX interfaces share attribute and thread-key state. Condition waits release the owned mutex and reacquire it after signal, broadcast or timeout. The scoped POSIX timed wait samples the absolute realtime deadline once and schedules the interval on the monotonic clock. Scheduling policy and priority are per-thread guest values. They do not change host scheduling.

C++ mutex and condition handles have a separate session-local registry. A blocked worker keeps its call pending until it can reclaim the mutex. A recursive C++ wait at depth greater than one leaves the lock untouched, following [AnyPS5 Threads.cpp](https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libc/src/Threads.cpp#L442-L463).

Timed microsecond sleeps park only the caller. The scheduler waits for the earliest timer when no other guest can run and checks cancellation during idle waits. Named and unnamed POSIX workers run cooperatively with separate stacks, TLS, errno slots and callback state. Up to 64 worker slots can coexist. Later creations may reuse CPU contexts after detached exits or consumed joins. Each lifetime receives a new FS handle and fresh registers, stack, TLS, errno and callback state. Joins and contended locks park at the service trap until another thread progresses. An all-waiting session stops with `scoped_workers_blocked`. Live thread-key destructors and explicit worker affinity attributes remain unsupported.

Scoped data protection requires a complete 16 KiB page range within one application data segment. Read-only segments cannot gain write access. Code, guards and runtime mappings are excluded.

The scoped launcher uses the existing session-local GameIntent initializer. Its 40-byte parameter record must contain the size and zeroed reserved fields. The scoped `vsnprintf` provider reads a copy of the guest SysV argument cursor. It supports bounded string, integer, pointer and floating-point conversions, with a 4,096-byte result limit. Unsupported formats stop before any output write.

The offline system-service subset releases the splash, reports foreground status and a full safe area, and acknowledges player dialogs without showing host UI. The native message dialog tracks initialization, completion and termination. Only single-button OK notices can complete without a UI. Choice and progress dialogs stop execution. Console output is discarded after checking the supported format and computing its length.

The scoped controller starts at rest. The virtual user maps to one standard port, with session-local light, vibration and trigger state. The launcher maps read-only AGC default register tables only for verified imports. Requests require initialization of the requested version. The scoped v7 compatibility initializer reads the low 32 bits of the second argument and ignores the first argument. Version 13 keeps its existing state checks and measured defaults.

The v7 public and internal tables use separate guest addresses from v13. A scoped defaults import reserves space for both versions before startup. Each compact record holds a key, a packed location and a zero word. Each populated bank ends at an unmapped guard. Lookup verifies the descriptor, pointer tables and register words. The separate flat context-state export is outside this adapter.

Regenerate the v7 data from the [pinned AnyPS5 numeric tables](https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceAgc/Command/include/RegisterDefaultsData.hpp) with `python3 tools/agc7_defaults.py RegisterDefaultsData.hpp`. The generator verifies the input digest and writes the header to standard output.

After AGC initialization, scoped shader creation relocates guest metadata and program register pairs. It checks application segments, mapped allocations or live header allocations and requires GPU-readable code. A failed output write restores the previous header. This path registers metadata only. The scoped report separates the initialized AGC version, successful defaults queries and shader calls from actual graphics submission.

The scoped console uses an offline Player account with a single pending login event on initialization. It reports US English and UTC with no daylight saving adjustment. Its integer conversions and string searches use bounded guest reads. Four 32-bit atomic operations rely on the serialized guest scheduler. The scoped VideoOut status describes a virtual 2160p SDR display at 59.94 Hz. Before submission its flip count stays at zero and no buffer is current. Registration accepts two uncompressed, 64 KiB aligned BGRA8 surfaces after checking the full linear or tiled footprint. A synchronous graphics sequence with a blank flip, scratch barrier and terminal interrupt updates the virtual flip count and time without selecting a surface or reporting a rendered frame. Closing a registered port reports busy. The scoped graphics adapter accepts the existing AGC initialization contract and checks guest mapping ownership and GPU visibility before registering display buffers. These checks do not execute draw commands.

Scoped command recording accepts a temporary 1 KiB CPU-only buffer directly after its descriptor within the active guest stack. The guest copies the encoded packets into GPU-readable memory before resolving the NOP payload and patching DMA, wait and release addresses. Stack storage does not qualify as a GPU submission. The ordinary launch path retains its existing scratch checks. Recording a DMA or wait command does not execute the transfer or satisfy the wait.

Use `--execute-scoped --capture-submission NEW_FILE` to save the first verified SubmitDcb snapshot. The launcher checks the command range against GPU-readable mappings and stops before execution. A saved snapshot does not establish GPU completion or presentation. Plain `--execute-scoped` can synchronously retire supported timestamp and immediate releases. It also handles a bounded synchronization sequence with optional event barriers, immediate DMA zeroing a scratch label inside a NOP, a release to the same label, a tagged equality wait and a global acquire. A supported terminal end-of-pipe interrupt wakes registered graphics listeners only after publication succeeds. It validates the full stream and writable label ownership before sampling the 100 MHz clock or publishing any label. Other packet streams stop before publication. The scoped SubmitAcb fallback accepts guest queues 0x20 through 0x58 and uses the same validated descriptor as SubmitDcb. Each queue has an independent serial. A suspend point advances the idle graphics queue serial without issuing an interrupt. Release counts do not imply a frame. The existing launch and real-time paths keep their own service policies.

The scoped recorder covers indirect draws, register lists, copy operations, conditional packets, markers, and flip requests. Recording a draw or flip does not render an image. Context state, event writes, indirect register packets, instance counts, reset, dispatch and automatic draw recording can invoke a main-image guest growth callback at packet group boundaries. It checks the returned capacity and retains the first packet pointer across buffer changes. Other recorders still require in-place space. Scoped primitive creation generates guest registers from the geometry shader and optional hull shader, with separate context and primitive outputs. Host graphics stage preparation remains unsupported. The scoped libc `setjmp` provider saves the calling thread’s nonvolatile registers, stack and return state, x87 control word and MXCSR. The launcher has no signal-mask provider and does not resume a saved context via `longjmp`.

Ordinary tables above 65,536 entries use sorted relative targets. Combined ordinary and PLT scans are limited to 2,097,152 records per image. The same limit applies to compact targets across all images. Individual metadata still has a 262,144-record budget. Generated startup checks target spans and conflicts, snapshots original compact bytes and restores committed compact batches if a compact store fails.

Keep all local paths, game data, shader artifacts, captures and logs outside the repository.

### Scoped startup replay

The reproducible boundary currently precedes execution. Build a fresh engine,
relocate the verified modules, restore the initial TLS template and stack, then
create fresh session providers. The generated scoped entry test compares the
initial registers, binding identities, memory isolation, initializer trap, guest
return and next deferred call across two engines. The canary stays random.
This check still replays guest initialization.

A later checkpoint must include the full CPU context (including vector and
floating-point state), page contents and permissions, TLS, direct allocation
and mapping identities, heap callbacks, per-thread keys, runnable order, parked traps, pending joins, stream offsets, file
identities, timer state and pending returns. Host pointers into a loader plan
cannot be serialized as guest state. Validate identity and reconstruct references
before resuming. Compare the resumed service sequence and effects against a
fresh execution before using it to shorten startup. The qualification cache
does not contain guest state.
