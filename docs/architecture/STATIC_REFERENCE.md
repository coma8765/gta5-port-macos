# Static ARM64 reference and replay checks

Use these diagnostics separately from [worker preparation](STATIC_COMPILATION_ARCHITECTURE.md).
Only the offline checker opens a reference. Never put one in a build, cache,
source tree or worker environment. Captures contain executable bytes, guest
state and identifying digests. Use a new private directory per capture, keep
the controls available locally and share only commands, revisions, aggregate
counts and failures.

## Generated controls

Use Python 3.10+ and Capstone 5.0.7. Set `BUILD` to the absolute path of
the [static Release build](STATIC_COMPILATION_ARCHITECTURE.md#selection-and-launch).
From the repository root run

```sh
python3 -B -m unittest discover -s tools -p 'test_arm_reference*.py'
python3 -B tools/test_arm_replay.py
cmake --build "$BUILD" --target ps5_live ps5run ps5_native_text scoped_validation_fixture gpu_replay scoped_entry_test
ctest --test-dir "$BUILD" --no-tests=error --output-on-failure \
  -R '^(cpu[.]arm_(reference_(static|graph|resume)|replay)|runtime[.](native_checkpoint_graphics|scoped_entry))$'
```

The Python tests generate their own instructions, tables and diagnostic
records. Expect four [CPU checks](../../src/cpu/targets.cmake#L472-L479)
and two runtime tests. The [graphics integration test](../../tests/runtime/native_checkpoint.py)
uses the static helper to exercise the real checkpoint stop on a synthetic
guest. A missing or skipped test leaves its coverage unverified.

## Static comparison

Use the same selected input for both sides. Set `BUILD` to an absolute
Release build with `ps5run` and `ps5_native_text`. Set `PRIVATE` to an
existing directory outside the source and build trees. Both capture commands
run independently of timed builds and take the shared background lease.
The optional wait is in seconds. A busy lease returns 75.

```sh
umask 077
python3 -B tools/reference_static.py capture --build-dir "$BUILD" \
  --source "$SOURCE" --output "$PRIVATE/control" --wait 600
PYTHONPATH="$OTHER_CHECKOUT/tools:$PWD/tools" python3 -B -m reference_static capture \
  --build-dir "$OTHER_BUILD" --source "$SOURCE" --output "$PRIVATE/candidate" --wait 600
python3 -B tools/reference_static.py compare "$PRIVATE/control" "$PRIVATE/candidate" \
  --control pathless
```

Run from the checker checkout. For older trusted compilers without the checker,
the second command loads their compiler modules and uses this checkout's
adapter. Use the matching extractor. Use `--control animal-well` for the other
pinned control and omit the option for generated fixtures. A changed pin
requires a documented explanation and review before adopting a new control.
For an additional byte-for-byte check of an uninstrumented, single-image
control, pass `--retained "$STAGE"` to capture. This checks the original
owner spans, exact entries, compact aliases, resume code, index and operands
against retained files without modifying them. Do this only with the
corresponding generator. The retained manifest also records the digest
of each scoped `imageN.inc` included by its ordinary unit. Older controls
that include `shared.hpp` directly remain readable. Semantic comparison
uses the normalized records independently of these layout-specific digests.

The adapter reruns the full discovery providers, lowering and graph selection
without a cutoff. It reads the compiler plan before linking. A future backend
with different internals should export its actual decisions in the same
format in a separate diagnostic run. Rerunning the old planner on its behalf
would only compare the old planner with itself. Final linked targets and
runtime behavior still need independent qualification.

The last file published is `manifest.json`. Schema 1 records the revision,
local compiler file digests (including research edits), extractor, Capstone
version and per-image identity, counts, page grants and stream checksums.
Image 0 is the main executable, followed by libraries in loader order. Each
numbered directory holds gzip streams of canonical compact JSON arrays, one
record per line. The checksum covers uncompressed lines including newlines.

| Stream | Key and fields in order |
| --- | --- |
| `decode.gz` | Start PC, bytes, mnemonic, ordered Capstone operands (kind, size, register, immediate, memory tuple), address width, implicit and explicit register access, publication boundary and discovery sources at each leader. A checked start ends with `checked` and its kind. Each native entry has `native`, block head, index, block length, new span size if present, ordered targets, condition and lowered body. |
| `variants.gz` | Start PC and variant. Ordinary, frame, bridge and graph copies carry remaining bytes, prefix charges, admission, memory proofs and exits. Graph copies distinguish external ingress, predecessor PC and retry suffix. Compact heads dispatch to the resume stream. Static owners have no bridge entries. |
| `resumes.gz` | Exact PC, remaining bytes, normalized handler digest, bound operands in use order with linked heads resolved to PCs, linear successor on a one-charge cut and fault prefix if the handler may refuse. |

A short entry needs one charge and the remaining guarded byte span. On a
fault the current instruction stays live. Subtract the starting index from
the fault prefix for an interior slice. Handler counts describe distinct
normalized bodies, independent of how many sites share each one.
Comparison stops at the first different image, stream and one-based row.
Inspect that row locally. Equal totals never excuse a record mismatch.

## Runtime comparison

Use a signed static worker built with the diagnostic stop. Both launches
start fresh with the same selection and no saved state. Capture takes the
exclusive project benchmark lease. The normal checkpoint save continues
execution unless the diagnostic stop is explicitly selected.

Use a new private `--stimulus` file per comparison. The capture tool creates
it once, then passes the same eight random bytes to each diagnostic launch
on standard input. This fixes the guest stack guard as an input, preserving
byte comparisons even when the guest copies it. Keep this file separately
from the records and reuse it for the candidate. The worker never opens a
reference. Ordinary launches always generate a fresh guard and cannot load
these diagnostic archives.

```sh
python3 -B tools/reference_replay.py capture --worker "$WORKER" \
  --ps5run "$BUILD/ps5run" --source "$SOURCE" --revision "$REVISION" \
  --stimulus "$PRIVATE/input" --calls 32 --output "$PRIVATE/replay" --wait 600
python3 -B tools/reference_replay.py freeze "$PRIVATE/replay"
python3 -B tools/reference_replay.py capture --worker "$CANDIDATE" \
  --ps5run "$OTHER_BUILD/ps5run" --source "$SOURCE" --revision "$OTHER_REVISION" \
  --stimulus "$PRIVATE/input" --calls 32 --output "$PRIVATE/repeat" --wait 600
python3 -B tools/reference_replay.py verify "$PRIVATE/replay" "$PRIVATE/repeat"
```

Supply full commit IDs. The pre-graphics Pathless stop requires zero submissions.
The historical deadline with zero submissions provides no graphics evidence.
For a full checkpoint after GPU retirement use `--submissions 1` in place of
`--calls 32` on both sides. This requires a working renderer and compares the
queue, word count and root command words of accepted submissions.

The checker verifies the archive checksum and compares the serialized CPU
slots and mapped guest memory, excluding the worker-specific header and
provider clocks. It also compares module inputs, service sequence, terminal
state, admission, total retired work, native charges, checked retirement and
reference calls and charges. A matching trigger alone is insufficient.
A mismatch returns 1. Missing evidence, a failed stop or an irreproducible
pair is inconclusive and returns 2. **Block runtime approval** until both
controls reproduce and candidates match them. No static comparison or cold
timing result can substitute for this check.

### First submission command buffer

For a packaged Animal Well input, run the following separately. Repeat with
the candidate worker and a fresh directory, then use `verify` as above.

```sh
python3 -B tools/reference_replay.py capture --worker "$WORKER" \
  --ps5run "$BUILD/ps5run" --source "$PACKAGE" --revision "$REVISION" \
  --first-packet --output "$PRIVATE/packet" --wait 600
python3 -B tools/reference_replay.py freeze "$PRIVATE/packet"
```

This uses `--capture-command-root` at the first submission before resource
collection, chain replacement or GPU execution. It takes no checkpoint
stimulus. Each launch must admit a static owner, retire native work, save
the live root buffer in PS5S format and stop with `submission_ready`. The
checker validates the queue, sequence, lengths and CRC, then compares the
digest of the entire saved packet, including the original command words.
This keeps the full resource capture limits unchanged. Preserve both files
for comparison. They omit referenced resources and cannot be used to claim
equal CPU state, submission retirement, rendering or pixel equality.
