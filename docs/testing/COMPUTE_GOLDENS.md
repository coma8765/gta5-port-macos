# Isolated compute Metal checks

Use the [standalone shader build and focused CTest](../../TESTING.md#compute-metal-goldens).
Run the [IR and graphics goldens](../../TESTING.md#golden-shader-regression-tests)
separately. Neither suite launches a game. Keep local images, submissions,
allocation files and readbacks outside the repository.

## Evidence

- **Registration** means the local executable contains an allocation.
  `gpu.golden.compute.inventory` checks the entire pinned inventory including
  duplicate counts, then requires all 41 compute identities to reject the
  generated control. Without `AW` this test skips.
- **Dispatch** requires a reduced command, a unique active compute header,
  the complete matching allocation and a checked entry span.
  `gpu.golden.compute.host` tests this without a device. It rejects ambiguous
  headers, stale bindings, a changed allocation tail, a truncated allocation,
  invalid grids, unsupported code and incorrect output ranges or words.
- **Verified output** requires completed Metal work and a comparison of
  the destination address, length and every word. `gpu.golden.compute.metal`
  checks 128 generated records with X and W exchanged and requires a second
  run with a changed final word to fail. `gpu.fill.metal` runs the original
  control independently. Missing devices skip these checks with code 77.

The generated checks earn **zero Animal Well executions**. Track real fill
(#2530), other buffer stores (#2531) and image stores (#2532) separately.
Label generated dispatches and recorded dispatches separately even when
both use the same local program.

## Adding a local case

Use [compute.py](../../tests/gpu/golden/compute.py) from a sibling test.
Call `inventory(probe, image, folder)` with paths and a private temporary
directory. It returns compute rows keyed by full SHA-256 with allocation
`.path` and registration count `.refs`. Keep the directory alive for the case.
Pass `verify(runner, programs, digest, submission, address, records)` the
`compute_golden` executable, that mapping, the full digest, a PS5S path,
the expected guest address and independently derived tuples of four
unsigned 32-bit words. Only `verified` qualifies. Propagate `unavailable`
as a skip. Validation and comparison failures raise errors, including
`unknown_dispatch`, `unsupported_translation` and `wrong_output`.

[compute.hpp](../../tests/gpu/golden/compute.hpp) exposes `compute_golden::Case`
for Objective-C++ tests. Its evidence retains the active header address,
allocation and instruction ranges, command offset, register state, grid
and validated fill destination. The current profile accepts one direct
dispatch before the first draw with no intervening synchronization.
It reads inline payload words and overwrites the entire linear uint4 view.
The shared FillBatch checks ordering and aliasing before encoding.
For other layouts, add the corresponding runtime validation and typed
comparison before admitting the case. Never select a renderer by digest
or derive the oracle from the renderer.
