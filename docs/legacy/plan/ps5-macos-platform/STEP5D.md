# 5D · Libc startup returns

[5C](STEP5C.md) established the transfer to libc. The first call can return
under a narrow condition. The pinned PS5 library defines the imported function
as a single x86-64 near return in execute-only text. The next two calls register
the startup callback and the executable finalizer with `atexit`. The registration
profile stops before the entry stub calls `DT_INIT`.

## Identify the calls

Follow each direct CALL in the [entry prefix](../../../../src/runtime/native_startup.cpp)
through the corresponding PLT jump to the matching JUMP_SLOT relocation. The return
addresses below are offsets from the relocated entry, independent of load bias.

| CALL offset | Return offset | libc NID | Public name evidence |
| --- | --- | --- | --- |
| 20 | 25 | `bzQExy189ZI` | [`_init_env`](https://github.com/idc/ps4libdoc/blob/a71315e7f36e312ae71e9e3a92982e9ffbfc725f/system/common/lib/libc.sprx.json#L1871-L1874) |
| 28 | 33 | `8G2LB+A3rzg` | [`atexit`](https://github.com/idc/ps4libdoc/blob/a71315e7f36e312ae71e9e3a92982e9ffbfc725f/system/common/lib/libc.sprx.json#L12838-L12841) |
| 40 | 45 | `8G2LB+A3rzg` | [`atexit`](https://github.com/idc/ps4libdoc/blob/a71315e7f36e312ae71e9e3a92982e9ffbfc725f/system/common/lib/libc.sprx.json#L12838-L12841) |

The names come from PS4LibDoc 9.00. Use them as labels only. Check the PS5
import's module, library, versions, ABI and function kind independently.
Resolve local identifiers in the context of their owning module.

## Verify the first return

For local reproduction use the [pinned image and qualification procedure](STEP5C.md#how-to-reproduce).
Check the matching definition in the bundled `libc.prx` without loading
the library into the session. Require a unique eligible function of size
one backed by immutable executable file data. Check for overlapping
relocations and decode the entire function as a near RET without an immediate.
A matching NID or a longer function beginning with RET cannot establish this
contract by itself. Keep the library and detailed reports private.

The ordinary 64-bit [CALL](https://www.felixcloutier.com/x86/call) and
[RET](https://www.felixcloutier.com/x86/ret) rules give an independent test
oracle for the generated guest.

- At the first trap, the saved trap RIP points past INT3. The caller's
  continuation is the eight-byte word at guest RSP. Check both independently.
- On return, RIP equals entry + 25 and RSP increases by eight. Preserve all
  other registers, including a nonzero RAX sentinel, and leave memory intact.
  The function reads no arguments, uses no TLS and produces no status code.
- There is no service error return to synthesize. An unreadable stack word,
  wrong continuation or unrecognized target must stop dispatch before
  changing guest state. Check cancellation and repeat in a fresh session.
- The caller saved the original RSI in RBX. After the return it moves RBX into
  RDI and issues the second CALL. At that boundary verify the guarded callback
  in RDI and the new stack word at the same stack depth.

## Bounded result for `_init_env`

Build in Release and use the [archived runner instructions](https://github.com/coma8765/gta5-port-macos/blob/5480f529554a49bb7cf7254f38786ee73171c4166cbcbfbcdd912658613afeda/README.md#steps-5c-and-5d-bounded-startup)
with `--execute-init-env`. The original `--execute` mode keeps its first-call stop.
The new mode checks the protected definition, reserves the byte after its trap for
an original RET stub and checks the second PLT slot before entry. Neither the
mixed-permission BSS tail nor guest TLS data is accessed by the added path.
The only new guest instructions are the return, callback move, CALL and PLT jump.

The combined build of [the guest](https://github.com/coma8765/gta5-port-macos/pull/22)
and [the service](https://github.com/coma8765/gta5-port-macos/pull/23) with the live
adapter passed 44/44 Release tests including eight read-only private checks and
15/15 CPU-off tests. The execution gate passed 14 controls, 20 launches, 100
cancellations and 100 schedules. Worst batch p95 was 6.478 ms single and
6.114 ms paired for the synthetic tick. These timings do not measure game speed.

Five dispatches reached the unresolved second import with the expected guarded
callback and caller frame. The runner verified the source digest after teardown.
No callback was registered, no constructor ran and no graphics submission occurred.

## Verify both `atexit` registrations

Static analysis of the pinned PS5 libc identified a protected 75-byte
`atexit` export. It stores the callback from RDI in a kind-1 record with
no argument or shared-object handle. The common helper prepends a 48-byte
node to a list, using 64 static slots before requesting dynamic storage.
Success returns zero. A null allocation returns `EAX = 0xffffffff` before
linking a node. Registration can therefore succeed beyond the initial pool.

The evidence applies to the digest-pinned library. The opt-in profile checks
the unique protected function, its complete executable backing and absence of
overlapping relocations. It resolves one additional PLT slot (402 remain
deferred). The service checks each saved return PC, expected callback, slot
and stub before registration. An original stub transfers the 32-bit result to
EAX and performs a guest RET. A stop at each continuation checks the stack
and return value before allowing the next instruction.

Normal finalization walks from the head, marks each selected record inactive,
calls kind-1 callbacks without arguments and unlinks the record. This agrees
with [POSIX callback order](https://man7.org/linux/man-pages/man3/atexit.3p.html).
The runtime models registrations in a per-session guest callback list.
It never passes a guest address to host `atexit`. Generated guests exercise
normal exit separately from bounded startup.

At entry + 33, the caller loads the executable finalizer into RDI. The CALL at
+40 reuses the same PLT entry. Check both continuations and stop at +45 before
the CALL to `DT_INIT`. Neither callback runs during registration.

The [FreeBSD amd64 loader](https://github.com/freebsd/freebsd-src/blob/9c5a91f96994139211aa9900dcf98a358869a854/libexec/rtld-elf/amd64/rtld_start.S#L34-L41)
passes an exit procedure in RSI and its [startup stub](https://github.com/freebsd/freebsd-src/blob/9c5a91f96994139211aa9900dcf98a358869a854/lib/csu/amd64/crt1_c.c#L48-L60)
registers that procedure for cleanup. This suggests a role for the first
callback. Its PS5 implementation remains unverified. The live runner supplies
a synthetic guard and must stop before invoking it at exit.

### Reproduction and limits

Use the [Release build](../../../../README.md#build-and-test), then run
`ctest --test-dir build -R 'runtime[.](bounded|native_boundary|live_backing)' --output-on-failure`.
The original generated guest checks EAX after each registration and checks
a memory marker before exit. With 65 distinct callbacks and no extra storage,
the last registration fails and the first 64 run in reverse order. With one
extra record, all 65 run. The capacity is a controlled allocator input for
this experiment, not a measured PS5 limit. The tests also reject a changed
return slot, callback argument or stub, exercise cancellation and budget
exhaustion, and repeat with a fresh session.

The generated exit path uses a checked stack slot, a fresh CPU context per
callback, shared guest memory and TLS, and the same session budget. A callback
must return to the configured landing address with the expected stack.
Nested registration during finalization, guest library unloading and concurrent
exit are outside this profile. If the synthetic startup guard is reached,
`guarded_exit_callback` ends the run without executing the guard. Teardown
alone always discards callbacks. It never simulates normal process exit.

For the pinned input, `--prepare-atexit` checks the additional binding without
running the guest. `--execute-atexit` enables both registrations. The LEA forms
an address in immutable executable text without reading it. The added CALL
uses the already verified writable stack frame and the same readable PLT slot.
No callback body, new TLS access or mixed-permission BSS page is needed.

### Extended live result

The Release build based on `79e4848` passed 44/44 tests with CPU enabled,
including eight read-only private checks, and 15/15 with CPU disabled.

| Mode | Verified stop | Dispatches | Single p95 (ms) | Paired p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| `--execute` | `service_boundary` | 3 | 15.950 | 22.008 |
| `--execute-init-env` | `unresolved_call` | 5 | 14.363 | 5.647 |
| `--execute-atexit` | `before_dt_init` | 8 | 5.642 | 19.840 |

All three runs verified the original digest after teardown. Each passed 14 controls,
20 cold launches, 100 cancellations within 100 ms each and 100 seeded schedules.
The numbers show worst batch p95 for generated workloads. Two paired runs exceeded
16.67 ms. Real-time performance remains unqualified.

Eight dispatches returned through entry +33 and +45 with success. Both
registrations stayed in the session, no callbacks ran and the digest matched
after teardown.

## Execute DT_INIT

Use `--prepare-dt-init` to check the pinned image and relocated tables without
dispatch. The ascending range is empty. The reverse table contains 144
file-backed executable targets followed by an all-ones sentinel. Only this
extended path maps the writable end of BSS within the final mixed page.
The remaining bytes stay inaccessible.

`--execute-dt-init` lets entry issue the call on the original thread. Check
each indirect call against the table, then check the saved return address
and stack on return. A hook checks stops even inside cached translation
blocks. The 64-page stack, five-second deadline and 65,536 dispatch ceiling
cover the entire attempt. A register-form VDIVSS correction handles the
distinct numerator on Unicorn 2.1.4 for the qualified arithmetic subset.

Four typed libc imports can return through checked guest stubs. These cover
finite positive-base powf, bounded memset, type-2 mutex initialization and
destructor registration. Handles and registrations expire with the session.
Lock operations, destructor execution and normal exit remain unqualified.

The pinned run returned through all 144 constructors and 1,123 service calls
in 15,343 dispatches. Execution stopped at entry +50 with the original caller
stack restored. The source digest matched after teardown. The generated
timing check exceeded the frame budget. Real-time performance remains open.

## Reach main

`--prepare-main` also verifies the argument setup and direct call into
immutable executable text. `--execute-main` continues on the same guest
thread after the return from DT_INIT. It checks argc, argv, null envp,
the saved return PC, stack depth and FS before executing the body.

The pinned guest enters main, clears a four-byte stack value and calls a
helper that clears a 40-byte parameter block. Both memset calls must match
the expected return PC, destination, fill byte and length. The helper writes
the size into the first word. The next import is `sceNpGameIntentInitialize`
(`m87BHxt-H60#L#M`). Verify the unresolved slot, caller PC, frame and complete
parameter block at that boundary. No result is supplied for the import.
The game loop, video output and rendering remain beyond this stop.

The generated test takes a separate path. Its main checks arguments, changes
a guest marker and faults deliberately. The test also rejects a changed
argument source and a call into writable storage, and checks that the budget
does not restart at the end of DT_INIT.

## Initialize game intent

The opt-in `--prepare-game-intent` profile binds one additional function,
leaving 397 deferred slots. `--execute-game-intent` continues on the same
thread and budget as main. The earlier modes keep their original stops.

### Evidence and limits

The pinned caller passes a pointer in RDI to a 40-byte block containing a
little-endian 64-bit size followed by 32 zero bytes. It saves EAX as a
signed 32-bit status. Its negative and nonnegative branches converge before
the next import, so reaching that import alone cannot establish success.
The [fpPS4 declaration](https://github.com/red-prig/fpPS4/blob/04cefd43e6fddd1ab033e7980cd356d14c964905/src/np/ps4_libscenpgameintent.pas#L17-L21)
independently matches the observed parameter layout.

For null input before initialization, the model returns `0x80553804`
and remains uninitialized. See the [obSCEne hardware report](https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261018-gt-census.log#L820-L823)
and [AnyPS5's account of the probe](https://github.com/boykopovar/AnyPS5/blob/2f808686237f1e1cdbc5b2ccee739d85bcaa114f/docs/dev/debt/libSceNpGameIntent.md).

The supported non-null record initializes offline state owned by one session
and returns zero without changing the record. This is a compatibility model.
No independent hardware measurement of the valid call was available.
Unreadable records, other sizes, nonzero reserved bytes and duplicate
initialization stop locally. No shell, online service or intent delivery
is implemented.

### Verification

Check the selected provider, import slot, guest trap, direct call through
the PLT, argument pointer and stack frame before initialization. Validate
the guest RET and status before counting a return. A generated guest checks
both status values and exercises wrong-site, malformed-record and budget
stops. Service tests check failed reads, initialization state and isolation.

The live check requires the saved status to be zero, the record to remain
unchanged and the next import to be `sceVideoOutOpen` (`Up36PTk687E#K#L`).
Check its slot, caller PC, stack and four register arguments (255, 0, 0, 0).
The video service stays unresolved.

The qualified pinned run observed 144 constructor returns, 1,123 constructor
service returns and three main service returns in 15,361 dispatches.
The source digest matched after teardown. Generated workload timing exceeded
the frame budget, so real-time performance remains unqualified.

## Open video output

Choose **5D · Open video output** in the macOS launcher. The corresponding
CLI flags are `--prepare-video-out` and `--execute-video-out`. The new
profile binds one more import, leaving 396 deferred slots. The earlier
game-intent mode still stops at the video call.

The supported configuration is the exact tuple observed at the guest call.

| Argument | Register | Supported value |
| --- | --- | --- |
| User | RDI | 255 |
| Bus | RSI | 0 |
| Index | RDX | 0 |
| Optional parameter pointer | RCX | null |

The runtime checks the typed `libSceVideoOut.prx` binding, import slot,
guest call and return frame. A successful open creates one virtual port
owned by the session and returns the positive handle 1. The report exposes
the handle only after a checked guest return. A different tuple or another
open of the occupied port stops locally without allocating a replacement.
The same number in another session refers to that session's own port.

This is an offline model. The [AnyPS5 trace](https://github.com/boykopovar/AnyPS5/issues/1455)
also reports handle 1 for user 255 and bus 0. Hardware handle allocation and
error codes for other configurations remain unverified. Opening the port
does not allocate display buffers, submit graphics or present a frame.

The guest stores the handle and passes it into a helper. A single additional
checked memset clears four bytes before the guest sets priority 700. The
next unresolved import is `sceUserServiceInitialize` (`j3YMu1MVNNo#E#F`).
The check covers the saved and forwarded handle, priority address and value,
stack depth, caller PC and deferred user-service slot. All calls share the
startup deadline and dispatch budget.

The generated guest checks the handle and cleared bytes before calling the
user service. Tests also cover a wrong return site, a non-null parameter,
budget exhaustion at the trap, a fresh run, invalid user, bus and index,
duplicate opens and isolation between concurrent session objects.

The qualified pinned run returned through 144 constructors, 1,123 constructor
services and five services in main. It reached the verified user-service
boundary after 15,377 dispatches. The source digest matched after teardown.
The worst generated batch p95 exceeded the frame budget.

## Initialize the user service

Choose **5D · Initialize user service** or use `--prepare-user-service` and
`--execute-user-service`. The new mode binds `sceUserServiceInitialize`
and leaves 395 deferred slots. VideoOut mode still stops before this call.

The session checks the typed import and guest return frame before dispatch.
RDI must point at the four bytes cleared by the preceding helper. Read the
entire little-endian priority through checked guest memory and accept only
700. Retain the priority in the session and return zero without changing
the input. The [obSCEne hardware report](https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261018-gt-census.log#L1517-L1536)
records a successful initialization returning zero. The pinned guest supplies
the priority evidence. The offline model leaves other parameter shapes,
repeated initialization, sign-in and user enumeration unsupported.

Only a verified guest return exposes `user_service_priority`. The guest
compares the status and both branches converge, so the next check also
requires zero in EAX, the unchanged priority, the saved video handle and
the original stack depth. Verify the deferred slot, NID and caller address
for `scePadInit` (`hv1luiJrqQM#M#N`). Controller initialization stays pending.

Generated tests exercise a normal return, priority 701, a mismatched call
site, budget exhaustion and a fresh session. Service tests also cover a
four-byte record ending at a read-only page boundary, a partial mapping,
a null pointer, repeat initialization and independent service instances.

The qualified pinned run reported priority 700 and six service returns in
main. It verified the unresolved controller import after 15,380 dispatches.
The source digest matched after teardown. The worst generated batch p95
exceeded the frame budget, so real-time performance remains unqualified.
