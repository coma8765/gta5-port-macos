# From an import to a service call

Use [source inspection](INSPECTION.md) to identify what an image requests.
Then use a [runtime report](RUNTIME.md#read-a-validation-report) to check
which call actually ran. A name in an inventory can explain a symbol.
It cannot establish that the runtime implements the call or that the
guest received a valid result.

## Resolve the identity

1. Start with the importing image, symbol index, relocation and destination.
   Two images can use the same symbol index for different imports. Decode
   the local module and library references in the importing image.
2. Check the dependency, module, library, ABI, both version words, symbol
   kind and NID (the short import identifier). The [linker](../../src/loader/linker.cpp)
   distinguishes guest definitions, runtime offers and unresolved requests.
   A PLT jump slot supplies evidence of a function. An eager pointer write
   also needs evidence for the kind of the target.
3. Check the [provider catalog](../../experiments/live/provider_catalog.hpp)
   and [session registrations](../../experiments/live/scoped_providers.hpp).
   Selection depends on the required interface and the capabilities the
   session supplies. In particular, a terminal handler can stop with an
   explicit reason even when the linker resolved its slot.
4. For a call reached at runtime, compare the selected provider with the
   observed module, NID, caller and return convention. Check the first
   unverified step. A missing dependency, a deferred import and an invalid
   argument to an implemented service require different fixes.

The [service inventory](animal-well-services.csv) records one application's
imports and earlier provider classifications. The [inventory regression](../../tests/provider_inventories.py)
checks those rows against a specific source. Keep names and expected counts
in the tools and tests. Use the [import analyzer](../../tools/analyze_imports.md)
to compare other inputs, including plugin requests resolved during execution.

## Verify the inventory without game files

From the repository root, run `python3 -B tests/inventory.py` to check
identity handling, service labels and their source files. To exercise
the probes on generated applications, use the macOS tools from the
[build instructions](../../README.md#build-and-test). The probes can
inspect imports without a CPU backend.

```sh
cmake -S . -B build-imports -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF -DBUILD_TESTING=ON
cmake --build build-imports --parallel 4 --target \
  ps5_import_probe ps5_native_text scoped_validation_fixture
ctest --test-dir build-imports --parallel 4 --no-tests=error --output-on-failure \
  -R '^runtime[.](analyze_imports|import_lookups|inventory|inventory_compare|allocation_trace)$'
```

Expect five tests. These verify inspection and reporting. To check the
actual service response, use the provider tests below.

## Worked example — scePadInit

The [Pad provider](../../src/services/pad.hpp) identifies `scePadInit` by
NID **`hv1luiJrqQM`**. The [inventory profile](../../tools/inventory_profile.py)
uses dependency `libScePad.prx`, module and library `libScePad`, ABI
`0x209`, module version 257 and library version 1. The [fixture generator](../../tests/cpu/native.py)
encodes the symbol as `hv1luiJrqQM#M#N`. The suffix encodes references
local to that importer. Other images can assign different letters.

The [generated startup test](../../tests/runtime/native_boundary.cpp)
deliberately stops at this deferred slot after `sceUserServiceInitialize`.
It checks the preserved priority of 700, a zero return in EAX, the Pad
module, the lazy trap and caller return address `0x8021d5`. This
`unresolved_call` identifies the **next call** in the generated test.
It leaves the controller uninitialized.

In **Automatic**, the [session dispatcher](../../experiments/live/scoped_live.cpp)
routes the call to [ScopedPad](../../src/services/scoped_pad.hpp).
The Pad model cites the export and signature evidence and implements
one virtual controller per session.

| Call | NID | What to verify in Automatic |
| --- | --- | --- |
| `sceUserServiceInitialize` | `j3YMu1MVNNo` | [ScopedUser](../../src/services/scoped_user.hpp) accepts a null parameter or a readable four-byte priority from `0x100` through `0x2ff`. The test value 700 is one valid priority. |
| `scePadInit` | `hv1luiJrqQM` | The first call makes the controller ready and returns zero. Repeating it raises `pad_already_initialized`. |
| `scePadOpen` | `xk0AcarP3V4` | The initial user is `0x10000000`. The standard port with zero type, index and optional pointer returns session handle 1. |
| `scePadRead` | `q1cHNfGycLI` | Check the guest buffer and returned sample count. Exercise idle input, a press and release. A read alone cannot show that a game responded. |

## Add or change a provider

Record the argument widths, guest memory permissions, structure layout,
return value and side effects. Test a successful call and an independent
failure such as a partial mapping, an invalid handle or a repeated request.
Check which outputs can change on failure. For callbacks and waits, identify
the event that completes the operation. Returning success without that event
can hide a missing producer.

Run these checks from the [configured build](../../README.md#build-and-test).
They use generated inputs. Check that all five names ran and report skips.

```sh
cmake --build build --parallel 4 --target \
  pad_test scoped_user_test scoped_providers_test native_boundary_test
ctest --test-dir build --parallel 4 --no-tests=error --output-on-failure \
  -R '^(services[.](pad|scoped_user)|runtime[.](scoped_providers|native_boundary|import_lookups))$'
```

For a change to session state, also compare [fresh launches and restores](RUNTIME.md#check-a-change-across-applications).
