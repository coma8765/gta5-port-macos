# First five implementation PRs

> **Archived assignments.** Use [project status](../../../STATUS.md) for
> open work and [AGENTS.md](../../../../AGENTS.md) for the contribution process.

Give each agent the common instructions and one assignment below. Run A through E in parallel, each in its own checkout and build directory. These are proposed changes. The test names and paths refer to master `79278dd`. Keep the [first playable acceptance test](PLAN.md) unchanged.

## Common instructions for each agent

1. Check open PRs for overlapping work. Record your exact base and dependency commits. If the task already landed, verify its acceptance test and take the following handoff instead. Keep generated tests independent of the game.
2. Start with a failing regression. Show its failure before changing runtime behavior. Keep the existing diagnostic path and add the smallest implementation that passes. When a proposed new interface is involved, establish the test harness before recording the behavioral failure.
3. Build from the checkout root using the [repository prerequisites](../../../../README.md). Set `UNICORN_ROOT` to the absolute directory of the installed Unicorn 2.1.4 package containing `include` and `lib`. For A's private run, also set `SOURCE` to the authorized local image and `VORBIS` to the pinned decoder source. Keep both outside version control.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DPS5_CPU=ON -DUNICORN_ROOT="${UNICORN_ROOT:?set UNICORN_ROOT}"
cmake --build build --parallel
ctest --test-dir build -N
```

4. Run your focused command below. Require every listed test to appear and pass. A skipped test or an unavailable GPU is a coverage gap. For the integrated branch run `ctest --test-dir build --output-on-failure`. Run timing experiments separately from builds and tests.
5. Open one PR per assignment. Include the base, failing case, change, exact test commands, passed/skipped counts, first remaining blocker and next owner. Keep private artifacts local. No fabricated guest returns, title-ID dispatch, blanket success stubs or edits to unrelated profiles.

## A · Verify and advance one guest return

**Start here.** Master #90 reached a 36-byte copy. The pending runtime chain #91–96 and #98–103 reports a later VMOVUPD stop. The author of #104 reports an eight-word direct shader register write when combined with that chain. These are branch reports. Reproduce the selected base before deciding what to implement.

1. Use current master if the work has landed. Otherwise, to test the reported combination, use a disposable integration branch from master and fetch the two tips below. Inspect their history first. If the tips have diverged or no longer include the required changes, record the actual combination instead of trusting the PR numbers. Keep integration commits out of the feature PR.

```sh
git fetch origin refs/pull/103/head:refs/remotes/origin/review-103 \
  refs/pull/104/head:refs/remotes/origin/review-104
git log -1 --oneline origin/review-103
git log -1 --oneline origin/review-104
git merge --no-edit origin/review-103
git merge --no-edit origin/review-104
cmake -S . -B build -DPS5_PRIVATE_IMAGE="${SOURCE:?set SOURCE}" \
  -DPS5_STB_VORBIS_FILE="${VORBIS:?set VORBIS}"
cmake --build build --parallel
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^(cpu[.]vector|runtime[.](live_limits|live_texture|native_boundary)|private_live_prepare)$'
```

2. Run the preparation and capture commands in [PLAN.md](PLAN.md). Inspect the actual stop, the decoded instruction or import, register arguments, saved return, command-buffer cursor and remaining capacity. If submission was reached, preserve the capture and hand it to B. If qualification failed, resolve that failure before interpreting dispatch counts.
3. If the eight-word call is confirmed, write a generated case in `tests/runtime/agc_direct.hpp`. Inspect `src/runtime/agc_direct.hpp`, `agc_queue.hpp` and `agc_payload.hpp` in the same directory under `src/runtime`. Establish whether the caller supplies data or reserves space. Derive offset, count, payload ownership and return value from the verified call. Do not widen the existing 12-word reservation by merely changing its count check.
4. For an eight-value direct SH packet using the existing two-word layout, expect ten words total and a 40-byte cursor advance. Test exact capacity, one word short, wrong offset, unexpected source and failed cursor publication. On failure preserve bytes and cursor. Retain the primitive and pixel offset-swap regressions.
5. Wire only the verified caller through `experiments/live/start.cpp` and `src/runtime/dt_init.cpp`. Touch `profile.hpp` and the deferred-count test only if a new binding is required. Repeat the focused suite and private capture with a fresh output path.

**Pass** when the same session returns to the checked caller, the packet and cursor match the fixture and a later boundary is identified. If another branch already covers this site, apply this procedure to the first uncovered stop.

## B · Produce two immutable draw-state snapshots

**Files** — `src/gpu/commands.hpp`, `src/gpu/commands.cpp`, `tests/gpu/test.cpp`. Keep `inspect` and `decode_triangle` available. Add a separate state reducer over inspected packets. Use the generated draw marker only as a test boundary.

1. Start with the following words in a generated test. Supply a snapshot at address `0x100000080` containing the little-endian SH offset/value pair `{8, 0x44}`. Use the fixture's bank-relative offsets and normalize direct and indirect SH writes to the same register numbering.

```cpp
Word words[]{
    0xc0027600, 8, 0x11, 0x22,
    0xc0012d00, 3, 2,
    0xc0036300, 0x80, 1, 0x80000000, 1,
    0xc0012d00, 3, 2
};
```

2. Draws at word offsets 4 and 12 must see SH registers `0x2c08/0x2c09` as `{0x11,0x22}` and `{0x44,0x22}`. Overwrite the source arrays after reduction and confirm both snapshots remain valid. Test an explicit zero separately from an unknown register.
3. Remove the snapshot and require `missing_range` at word 7. Add a repeated write with no value change. Retain both draws while reusing equivalent state. Reject unsupported state mutation before emitting a dependent draw.

```sh
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^gpu[.](miniatures|c1|synthetic[.]submission)$'
```

**Pass** when the generated states compare exactly and inspection still handles the original fixtures. Hand C an owned draw record with a stable shader binding. Keep guest register semantics subject to capture verification.

## C · Compile a generated shader pair through Metal

**Files** — `src/gpu/shader/`, `experiments/gpu/offscreen.mm`, `tests/gpu/pair.cpp`, `tests/gpu/resources.cpp`. Keep the existing fixed shader as the comparison path.

1. Express UV output, interpolated UV input, texture-slot-zero sampling, RGB gain and RGBA export as typed operations. Reject truncated gain, wrong slot and incompatible interpolation before Metal compilation.
2. Emit Metal Shading Language for this small set. Compile in the offscreen harness and run the first existing texture fixture at gain 0.5. Use the same generated texture and sample positions on both paths.
3. Require the existing three RGBA8 samples to equal `(65,30,45,255)`, `(15,80,45,255)` and `(15,30,85,255)`. Replace texture contents without changing the binding and require updated pixels. Record compile time separately from draw time.

```sh
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^gpu[.](synthetic[.](pair|resources)|offscreen)$'
```

**Pass** when both paths agree with independent expected values. This proves the generated emitter only. Next, reduce the first captured shader to a regression and compare the same typed operations with the optional SPIR-V experiment in [GRAPHICS.md](GRAPHICS.md).

## D · Measure one CPU block before expanding translation

**Files** — `experiments/cpu/`, `tests/cpu/vector.cpp` and a new opt-in ARM64 experiment. Keep the production backend unchanged.

1. Use the existing `scalar_multiply_rhs_alias` fixture as the first differential case. For 3 × 2 with destination equal to the second operand, require 6, unchanged first source, upper XMM lanes from the first source, cleared upper YMM and preserved status flags. Repeat for negative zero, inexact rounding and underflow.
2. Run one translated block from the same initial state. Compare guest PC, registers, flags, memory and exit at a budget boundary, then resume. Append an unsupported operation and prove the fallback sees the exact next instruction without repeating the multiply.
3. Run the following controls without concurrent builds. Record single and paired p95 separately. Measure the candidate on the same block as the reference. Never compare a single-block time with the full tick.

```sh
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^(cpu[.]vector|cpu_serialized|cpu_serialized_tick)$'
build/ps5_serialized bench
build/ps5_serialized bench-pair
```

**Pass** when all differential results match and timing samples are reproducible. Keep the Rosetta probes synthetic. Apply [the backend qualification checks](EXECUTION.md) before considering any default change.

## E · Reject stale presentation and input after restart

**Files** — `src/macos/guest_window.mm`, `src/macos/guest_input.mm`, `tests/macos/guest_window.cpp`, `tests/macos/guest_surface.cpp`, `tests/macos/guest_presentation.mm`.

1. Extend the generated input-to-surface case with session A, a held key and a delayed presentation callback. Stop A before the callback. Start B with the same buffer index and sequence number.
2. Deliver A's callback after B starts. Compare the session generation before publishing any result. Require no presentation credit, input change or retirement of B's buffer. B starts neutral.
3. Deliver B's matching completion and flip in both orders. Only the matching presentation callback earns display credit, exactly once. Exercise focus loss and key release. Reuse the existing neutral → pressed → neutral pixel check.

```sh
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^macos[.]guest_(keyboard|window|surface)$'
cmake --build build --target guest_presentation
build/guest_presentation
```

Run the last command in an active desktop session. **Pass** when stale callbacks are harmless, the delayed-callback case credits B exactly once and the existing three-frame probe still passes. Hand A the session token and completion contract. The first live frame still requires a guest submission.

## Integration order

Merge independent regressions as they pass. Keep D experimental. Connect B to C using the generated fixture, then replay A's first private capture offscreen. Connect the session queue to E only after replay is verified. Run the three-launch menu and character-control check in [PLAN.md](PLAN.md). Record the first missing dependency if a handoff cannot proceed.
