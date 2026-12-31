# 5C Live — First bounded Animal Well execution

The pinned image reached its first libc import in three serialized Unicorn dispatches.
The runtime verified the selected function, INT3 address, saved resume RIP and
guest CALL return address. It destroyed the session and checked the source
SHA-256 again. No service returned, constructor ran or frame appeared.
Keep the detailed JSON and qualification logs local.

## How to reproduce

Follow the [archived Release build and run instructions](https://github.com/coma8765/gta5-port-macos/blob/5480f529554a49bb7cf7254f38786ee73171c4166cbcbfbcdd912658613afeda/README.md#steps-5c-and-5d-bounded-startup).
Use an arm64 Mac and Unicorn 2.1.4. The live experiment lives in
`experiments/live/` and accepts only the appendix SHA-256. The qualification
worker runs fourteen controls, 20 cold launches, 100 cancellations and 100
seeded schedules before the five-second guest deadline starts. A missing,
skipped or failing prerequisite prevents dispatch. The runner checks its own
Release configuration and linked Unicorn version. It verifies a shared build ID
derived from the runtime archives in the worker and controls before and after
qualification. Run `cmake --build build --target live_rebuild_check` to test
partial rebuilds and mismatched binaries in a disposable tree with inert input.

Preparation observes cancellation and the deadline between stages. Once the
image is pinned, teardown and digest verification still finish after a stop.

The diagnostic run tolerates slow synthetic ticks. A single-context worst batch p95 of 16.82 ms exceeded
the 16.67 ms cutoff, so this configuration remains unsuitable for real-time use.

## What changed

- [5C-A](https://github.com/coma8765/gta5-port-macos/pull/18) checks a complete set of 17 explicit stateless runtime replacements against native module and library names, local identifiers, raw version fields and ELF ABI. These replacements have no guest constructors or TLS. The rejected guest libraries stay outside the executable graph. The profile makes no claim about their actual initialization requirements.
- [5C-B](https://github.com/coma8765/gta5-port-macos/pull/19) checks a straight-line entry sequence, its PLT jump and its call to DT_INIT later in the stub. RDI points at the argument record, RSI holds a guarded callback and the stack has function-entry alignment. The main has no PT_TLS. The self pointer at FS suffices for the generated control and the verified prefix does not access TLS. Only the generated guest continues to test constructor ownership.
- [5C-C](https://github.com/coma8765/gta5-port-macos/pull/20) shares relocation and bounded dispatch. Every PLT slot is checked against its own trap before entry. The first typed target is identified by the imported NID and library. The other two typed call slots share the eager malloc and free addresses. All 403 remaining slots have distinct unresolved traps. No handler is installed.

The no-provider plan retains five unresolved eager writes. The explicit profile
binds both absolute references to the same read-only four-byte object, copied
from the pinned libc definition after checking its type, size, segment and lack
of overlapping relocations. A fresh guest-only stack guard supplies the third
data reference. The two function pointers resolve to stop traps. The private
differential test verifies that only these five decisions and three PLT decisions
change across all 3,223 records. The live runner reads back every write.

The last writable segment ends on the same CPU page as a segment with no
permissions. The experiment leaves that entire page inaccessible, including
the unused BSS tail. Extending execution beyond this prefix requires revisiting
that layout, TLS, callback and service behavior. Step 5D should reproduce the
observed call in a generated guest before considering a return to game code.
