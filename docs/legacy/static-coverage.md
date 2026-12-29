# Offline static ARM coverage

Use Python 3.10+ outside the production build. Keep all inputs private, including
the generated owner header. Only the aggregate JSON is suitable for sharing.
Freeze the executable, RX range, reference recording and inclusive frame window
before comparing variants. For a split N0 recording reserve the second half
after rounding the training half up. Never feed held-out counts back to selection.

## Compare a static owner with a private N0 run

Use the same loader-verified RX file and entry as the static build and its
original generated header. Use the checkout that generated it. This path needs
Capstone 5 and NumPy. Prepare a private JSON reference with these fields.

| Field | Source |
| --- | --- |
| executable_sha256 | SHA-256 of the original executable used for loader extraction, checked against the recording's inputs.json image |
| sha256, size | SHA-256 and byte length of the extracted RX, checked against the owner |
| base | RX start at recording time |
| first, last | Positive inclusive frame numbers |
| functions | Optional pairs of absolute entry PC and measured entry count over exactly this window |

Use lowercase hexadecimal digests and JSON integers for PCs and counts.

```sh
python3 -B tools/static_coverage.py "$REFERENCE" "$OWNER" \
    --rx "$RX" --entry "$ENTRY" --n0 "$RUN"
```

The [N0](fex-n0.md) reader validates the recording and counts each instruction
in the retired prefix of each observed block. It checks publication bytes
against the RX where they overlap. Unrecorded execution is outside this metric.
Reduced block totals lose partial-prefix information. Block hits and inferred
calls cannot supply function counts. Omit functions when unavailable.

The CLI replays default static discovery and lowering from the RX alone.
For a private provider experiment, call
`static_inventory(header, data, entry, seeds=..., providers=...)` with the
same [static inputs](arm-static.md#shared-candidate-api) as the owner build.
Pass its result to `compare(reference, inventory)` after generation. It decodes
the actual emitted owner spans separately. These measure instruction sites,
including interiors. An emitted site does not prove a public entry or successful
native execution. Runtime reachability is unknown in this mode.

## Compare private JSON inventories

```sh
python3 -B tools/static_coverage.py "$REFERENCE" "$INVENTORY"
```

Supply `instructions` in the reference as an array of `[pc, visits]` pairs
instead of using `--n0`. The inventory has its own `base`, matching RX `sha256`
and `size`, and arrays of absolute instruction PCs named `discovered`, `lowered`,
`emitted` and optionally `runtime_reachable`. Each stage must be a subset of
the previous stage. Supply the last array only with separate runtime evidence
for the same build and window. An empty array means zero sites. Omission means
unknown. Either input can also be used with the other mode's counterpart.

## Read the aggregate

PCs are compared by RX offset. Duplicate observations add, duplicate inventory
sites count once. For each metric, `weight` counts all in-image observations.
Outside weight is reported separately. Rank by descending count then ascending
offset and take the smallest prefix reaching 99% of that metric's weight.
Stage percentages use `hot_weight` as the denominator. `missing` ranks disjoint
weights by the first stage that lost each hot site. A loss at lowering includes
unsupported instructions. Unknown weight lacks runtime evidence. Null metrics
are unavailable. These percentages cannot establish a frame budget or FEX
dispatch share.
