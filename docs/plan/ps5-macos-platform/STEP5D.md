# 5D · First libc return

[5C](STEP5C.md) established the transfer to libc. The first call can return
under a narrow condition. The pinned PS5 library defines the imported function
as a single x86-64 near return in execute-only text. The next call forwards
the startup callback to `atexit`. Stop there before registering it.

## Identify the two calls

Follow each direct CALL in the [entry prefix](../../../src/runtime/native_startup.cpp)
through its own PLT jump to the matching JUMP_SLOT relocation. The return
addresses below are offsets from the relocated entry, independent of load bias.

| CALL offset | Return offset | libc NID | Public name evidence |
| --- | --- | --- | --- |
| 20 | 25 | `bzQExy189ZI` | [`_init_env`](https://github.com/idc/ps4libdoc/blob/a71315e7f36e312ae71e9e3a92982e9ffbfc725f/system/common/lib/libc.sprx.json#L1871-L1874) |
| 28 | 33 | `8G2LB+A3rzg` | [`atexit`](https://github.com/idc/ps4libdoc/blob/a71315e7f36e312ae71e9e3a92982e9ffbfc725f/system/common/lib/libc.sprx.json#L12838-L12841) |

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

## Bounded result

Build in Release and use the [local runner](../../../README.md#step-5c-bounded-startup)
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

## What blocks the next return

[POSIX atexit](https://man7.org/linux/man-pages/man3/atexit.3p.html) suggests
zero on successful registration, nonzero on failure and reverse callback
order at normal termination. It leaves specific errors undefined. Verify
the PS5 registration path, storage effects and failure result before
implementing it. The current callback is a guarded guest trap. Establish
its behavior at process exit separately.

An original guest should exercise multiple registrations, failure with
unchanged state, normal exit order, cancellation and restart. Keep callback
addresses in the session and never register guest code with host libc.
