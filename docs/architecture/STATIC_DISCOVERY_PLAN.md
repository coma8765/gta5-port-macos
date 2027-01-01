# Static instruction discovery plan

[Issue #1502](https://github.com/coma8765/gta5-port-macos/issues/1502) asks
how to recover more verified x86-64 instruction starts and explain the gaps
left in executable memory (RX). **Start with adjacent jump tables.** Measure
why each candidate failed before admitting new targets. Keep the existing
[static compiler](STATIC_COMPILATION_ARCHITECTURE.md), dynamic indirect
dispatch and checked exits. This plan changes no compiler or runtime behavior.

## What landed

| Request | Evidence on [`9501cef7`](https://github.com/coma8765/gta5-port-macos/commit/9501cef7be6d0765c1954ca027db929bce93565d50b72c845372d2bc4ba1847f) | Remaining work |
| --- | --- | --- |
| Jump tables | [#1512](https://github.com/coma8765/gta5-port-macos/pull/1512) closed [#1508](https://github.com/coma8765/gta5-port-macos/issues/1508). [StrictSwitches](../../tools/arm_switches.py) handles signed relative offsets, unsigned guards, low-bit masks, zero-extended bytes, reversed additions, independent scheduled operations and nested switches in later rounds. | A conflicting reference rejects a table. Prove tighter bounds and additional instruction sequences. |
| Exception handlers | [unwind_starts](../../src/runtime/native_unwind.hpp) validates indexed version 1 `zR` records. Overlapping extents suppress lengths for the image while preserving starts. | Validate `zPLR` and landing pads from language-specific data areas (LSDAs). |
| Import resolvers | [Native seeds](../../src/runtime/native_seeds.hpp) cover initializers, symbols, relative relocations and unwind starts. [Callback slots](../../src/runtime/native_callbacks.hpp) identify selected import arguments for [pointer discovery](../../tools/arm_pointers.py). | Verify resolver code against each import relocation. Callback evidence alone cannot establish a resolver entry. |
| Limits and efficiency | [#1519](https://github.com/coma8765/gta5-port-macos/pull/1519) removed the five-million cutoff. [discover](../../tools/arm_static.py) defaults to one attempt per RX byte, attempts each offset at most once and keeps explicit limits. The entry, direct edges and continuations already use a queue. | Providers still receive full snapshots. Strict discovery remembers a jump end before proving its targets. Revisit affected branches when evidence changes. |
| Reporting | [analyze_eboot](../../tools/analyze_eboot.py) separates checked exits, unsupported sites and invalid decodes. It reports image budgets, indirect transfers, an aggregate cap flag and untyped gaps. On this revision `--extended` needs no second pass. | Identify unresolved branches, distinguish stop reasons and classify RX intervals conservatively. |

## Baselines and open estimates

| Main image | Decoded | Lowered | Checked | Evidence |
| --- | ---: | ---: | ---: | --- |
| Animal Well 01.000.011 | 509,855 | 508,085 | 1,770 | Fresh offline capture and analyzer inventory at `9501cef7` |
| The Pathless 02.000.000 | 23,225,320 | 23,168,942 | 56,378 | [Published comparison #1561](https://github.com/coma8765/gta5-port-macos/pull/1561) and [reference pins](../../tools/reference_static.py) |

For Animal Well, the analyzer's `scan` used the output of the
[reference extractor](../../tools/reference_static.py). Repeating discovery
on that snapshot with only the optional unwind lengths withheld gave 509,523
instructions. Restoring the lengths retained every start and size and added
332 instructions covering 1,457 bytes. The full inventory covered 2,501,936
of 2,559,132 RX bytes.
Its 7,024 gaps totalled 57,196 bytes. The 1,093 indirect transfers include
both calls and jumps. Their unresolved count is unknown.

For The Pathless, #1512 measured 3,895,254 additional RX bytes in the
then-extended pass (90.3679% to 94.2756%). The issue estimates 4,418,969
bytes from bounds, 1,648,379 from adjacency and 430,489 from nested or
alternative forms. The 6,497,837 total predates that work. Remeasure each
family against current master on the same input. Count new starts per image
and the union of newly covered intervals so overlapping families get no
double credit. Report already covered, newly verified and rejected candidates
by reason. Never derive a remaining target by subtraction.

## Implementation order and acceptance

Use one focused change per follow-up. Steps 1 and 2 have priority. Steps 3
and 4 can proceed independently after step 1 establishes how to record
evidence. Step 5 consumes the results of all four. Reuse the same providers
for the worker and analyzer. Keep comparison logic in tests.

### 1. Record switch evidence and discovery limits

At the existing [provider factory](../../tools/arm_prebuild.py), retain
per-image evidence linking each candidate to its originating branch, slot
range, proof or rejection and the targets discovery actually accepted.
Keep this diagnostic information separate from the generated worker. Preserve
the [original table provider](../../tools/arm_tables.py) and its independent
budget. Only the supplemental recognizer requires validated function extents.

* Report explicit attempt exhaustion, eight rounds without convergence and
  table reads refused for lack of budget separately. Preserve the aggregate
  `capped` flag. Keep the hard limits of 1,000,000 metadata proposals per
  image and 500,000 provider proposals per round before deduplication. Preserve
  extraction overflow diagnostics and publish no partial report on error.
* In [table tests](../../tests/cpu/test_arm_tables.py), two nested four-slot
  tables already produce two unique targets with seven slots and three with
  eight. Both runs leave `capped` clear. Require one budget refusal only in
  the first run. The ten-switch chain must still stop after eight rounds.
  Keep the [5,000,001-instruction control](../../tests/cpu/test_arm_static.py)
  uncapped and verify explicit exhaustion separately.

### 2. Prove adjacent tables and revisit affected branches

1. Index validated table references per image. A neighbor bounds the space
   available. Require independent proof that every reachable index fits,
   for example a dominating unsigned check tighter than a subsequent mask
   that preserves those values. Reject alternate entries bypassing the check.
   Keep `test_conflicting_table_does_not_shorten_bound` negative. Never truncate
   to a plausible prefix or scan until the first invalid slot.
2. Extend the existing register trace one observed form at a time, starting
   with a generated test for a full-width copy between the relative addition
   and the jump. Reject partial writes, unknown clobbers and ambiguous bases.
   Require all 2–1,024 slots in one immutable range. Every destination must
   be an instruction start inside the dispatching function compatible with
   known boundaries. Reject the whole candidate on one bad slot.
3. Replace repeated provider scans with a worklist of new or split blocks
   and dependent branches. Key dependencies by image and terminal instruction.
   Recheck only changed guards, predecessors, source labels, extents or
   table references. Keep each round's view immutable and publish sorted
   proposals together. Stage new adjacency proofs until conflicts settle.
   Discard ambiguous groups and their dependent proposals on late conflict
   or exhaustion. Charge every supplemental slot read, including rejected
   reads and retries, against the same 16,384 per image.
4. The original table provider resets its 16,384 slots each round. Replay
   cached costs and proposals in the original row order, including duplicates
   before deduplication. With a four-slot test budget, a cached four-slot
   table must still consume the next round's allowance before a newly
   exposed table can spend it.

Require exact target sets in both discovery orders for adjacent and nested
tables, late proof, late conflict, a split and a cycle. With unchanged
evidence require zero repeated proofs, fewer block visits on the nested chain
and identical published rows, sources and inventory. Keep the generated
[analyzer and worker test](../../tests/runtime/test_analyze_eboot.py) at 11
decoded instructions with extents and seven without, with both cases present
in the main and relocated library entry tables when enabled.

### 3. Validate exception metadata

Extend the existing unwind reader. Allow only observed personality, LSDA
and range encodings. Bound augmentation lengths, variable-length integers,
address arithmetic and call-site rows by verified file-backed read-only
ranges. Keep the independent index walk and 500,000-entry ceiling. Never
execute unwind instructions or follow the personality routine.

Publish a function start only for a matched frame record. Require each
protected range and nonzero landing pad to belong to its unambiguous function,
with a compatible instruction boundary at the pad. Give pads their own seed
source and no invented function length. Extend [seed tests](../../tests/runtime/native_seeds.py)
with mixed records, zero and duplicate pads, truncation, overflow, writable
storage, overlap and interior destinations. Require exact unique starts,
zero spurious pads and unchanged independent `zR` results on optional
metadata rejection. Account separately for the issue's 72 pads and seven
function entries on The Pathless, including any already discovered.

### 4. Verify import resolver stubs

Use the [loader's relocation records](../../src/loader/module.cpp) and
[validated mappings](../../src/loader/mapping.cpp). Supply main-image import
metadata to [seed extraction](../../src/cli/native_text.cpp) even when
callbacks are omitted. Use each library's own imports and load bias.
Start with unambiguous undefined functions and zero-addend PLT
`R_X86_64_JUMP_SLOT` relocations. From a verified thunk, match its
slot address, resolver tail, relocation ordinal and shared dispatcher in
immutable executable bytes. Require compatible instruction boundaries.
Never read the mutable slot as a target or change runtime binding.

Test reversed relocation order, incorrect index or slot, duplicate claims,
`GLOB_DAT`, truncation and a relocated library in [native text](../../tests/runtime/native_text.py),
[library](../../tests/runtime/native_libraries.py) and [pointer](../../tests/cpu/test_arm_pointers.py)
fixtures. Require one match per proven resolver, zero matches for an
eager-only slot without a resolver tail and one copy of shared code. Group
unmatched slots by reason. Reconcile the issue's 1,636 slots separately
from its 16,444-byte estimate. Count only previously undiscovered RX bytes.

### 5. Explain every byte and indirect transfer

Extend the analyzer with versioned, additive interval and branch reports.
Keep existing summary fields and CSV columns usable. Derive instruction
classes from [the compiler inventory](../../tools/arm_native.py). Classify
gaps only with independent evidence, such as a validated in-RX table or
alignment fill between verified boundaries with no incoming edge. Keep
ambiguous fill, invalid tails and unreachable code-like bytes unresolved.
Gap classification must never seed discovery.

* Require sorted disjoint intervals covering exactly each image's RX bytes.
  Count lowered code, checked exits, unsupported instructions, verified
  data, padding and unresolved bytes separately. Reconcile decoded sites
  with lowered + checked + unsupported. Invalid attempts remain separate.
* Classify each indirect site once by target evidence (exhaustive set,
  verified subset or none). Report partial and absent proofs as unresolved
  independently of any limit. A callback argument or continuation proves no callee.
  All three counts must sum to the indirect inventory.
* Test mixed code and data, padding with and without a branch into it,
  checked traps, an invalid suffix, a partially valid legacy table and
  indirect calls with and without evidence. Require equal ordered results
  with one and two analyzer jobs on a multi-batch fixture, excluding timings.

## Regression checks for each change

Use Python 3.10+ and Capstone 5.0.7. Set `BUILD` to a separate
[Release build](../../README.md#build-and-test) with testing enabled. The
offline checks need `ps5_native_text` and `ps5run`.

```sh
cmake --build "$BUILD" --target ps5_native_text ps5run --parallel 2
ctest --test-dir "$BUILD" --no-tests=error --output-on-failure -R '^runtime\.(native_text|native_libraries|analyze_eboot)$'
python3 -B tests/runtime/native_seeds.py "$BUILD/ps5_native_text"
python3 -B -m unittest discover -s tests/cpu -p 'test_arm_*.py'
python3 -B -m unittest discover -s tools -p 'test_arm_reference*.py'
python3 -B tests/integration/animal_well/test_runner.py
```

Capture fresh [offline references](STATIC_REFERENCE.md) under the project
lease. For unchanged behavior require exact agreement on ordered records,
page grants and counts. The comparator checks seed identity and stops at
the first difference. For intentional additions, first verify identical
executables, mappings and RX bytes. Merge the two private `decode.gz`
streams by image and instruction address to compare every prior instruction's
bytes, size and checked kind. Require zero lost or resized starts and
explain every new start and any changed graph.
Require zero capped, skipped, invalid or unsupported results on both pinned
controls. Review any proposed pin changes separately. Keep legacy snapshots
readable, seed provenance deterministic and cache identities sensitive to
each image's metadata. Publish only revisions, commands and aggregate results.
Static coverage alone cannot establish runtime compatibility.
