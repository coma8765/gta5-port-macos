# FEX data mapping and reuse

FEX and its Unicorn fallback use one private, anonymous host allocation for
each new guest mapping. The host faults in data pages on demand. Permission
metadata costs one byte per 4 KiB guest page. `FexMemory::mapped_bytes()`
counts live guest bytes, including executable regions. The optional byte
limit defaults to 128 TiB and leaves loader and application limits in place.
It does not bound host virtual reservations, metadata or resident memory.

## Removing a range

Call `Engine::unmap_data` from the serialized engine owner between guest
runs. Finish any outstanding use of borrowed pointers first. There is no
concurrent access protocol for changing the map while a guest runs.
Removal retires pending GPU writes. Recursive removal during a retirement
callback fails. The range must be nonempty, aligned to 4 KiB and contained
in a single checked read-only or read-write data record. GPU-visible ranges
require 16 KiB alignment. Code and unmapped gaps are rejected.

Surviving fragments are allocated before Unicorn detaches the range.
They share the original allocation, preserving the addresses and contents
of neighboring guest pages even when they share a 16 KiB host page.
The engine clears cached region pointers, translation entries, jump pages
and Unicorn translation blocks. Epoch changes invalidate borrowed native
windows. Remapping the hole creates a fresh zero-filled allocation.

Whole host pages within a removed fragment are offered back to macOS with
`MADV_FREE_REUSABLE`. Reclamation is advisory. The original virtual reservation
lasts until the last fragment disappears. Unmapping small scattered holes can
therefore recover guest budget while retaining host address space.

## Verification

Use a fresh [checked FEX build](fexcore.md#build-and-selection) on Apple
Silicon with permission to execute JIT code.

```sh
ctest --test-dir "$BUILD" -R 'cpu\.(continuous_)?fex_(unmap|memory|vector_memory)$' --output-on-failure
```

The unmap tests reserve 5 GiB, sample residency with `mincore`, touch three
separated pages and remove a 4 GiB range. They check accounting, failed
detachment, remapping, neighbor integrity, GPU retirement and guest faults
after a previously valid access. The vector tests compare full destination
registers across budget boundaries. A skipped JIT test does not verify
execution.
