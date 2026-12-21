# Capture and replay GPU submissions

Build on Apple silicon using the [normal Release setup](../README.md#build-and-test).
Choose private paths outside the checkout. Captures, shader exports and rendered images
can contain proprietary data. Only replay trusted local inputs, especially compiled
Metal libraries.

## Development loop

Start before the producer of the first resource you want to investigate. Use a
[compatible CPU checkpoint](scoped-checkpoints.md) if available.

```sh
cmake --build build --target ps5_live gpu_replay --parallel
build/ps5_live "$GAME" --execute-scoped \
    --checkpoint-load "$PRIVATE/startup.ps5state" \
    --gpu-capture-dir "$PRIVATE/captures"

replay=build/experiments/gpu/gpu_replay
"$replay" "$PRIVATE/captures" --analyze-all > "$PRIVATE/analysis.jsonl"
"$replay" "$PRIVATE/captures" --render --output "$PRIVATE/frames-1"

# After editing the packet decoder, resource resolver or renderer
cmake --build build --target gpu_replay --parallel
"$replay" "$PRIVATE/captures" --render --output "$PRIVATE/frames-2"
```

Use new directories each time. The live run can stop on an unresolved service
or unsupported GPU command. A finalized stream can still include the failing
submission. Inspect its `retired_at_capture` flag. A new decoder may successfully
replay that submission offline. A killed process can leave an incomplete journal
which the reader rejects. An empty capture means no submissions reached the hook.

The checkpoint flag is optional. A normal checkpoint-save trigger can end a capture.
The failure-search mode runs multiple passes and cannot share a stream. The legacy
`--capture-submission` and stream writer are mutually exclusive. The capture
session itself is never part of the CPU checkpoint. A later restore starts with
empty capture register history. Recapture earlier if inherited bindings are needed.

Both offline modes also accept an independent v1 `.ps5s` file, a directory
with `frame.ps5s`, or numerically named files or subdirectories in sequence.
For stream captures always pass the root directory. A loose file has no journal
clock observations. Existing single-file modes and raw output remain available.

## Reading the result

* Both modes write one JSON object per submission followed on success by a summary.
  Queue ID and sequence identify guest work. The index is global capture order.
* `--analyze-all` never executes commands. It inventories packet counts, recognized
  programs, descriptor formats, capture-time unresolved ranges and built-in decoder
  findings. For labels supplied by a prior retired synchronization submission,
  `label_dependencies` identifies
  its producer by index. A gap, overlapping observation or unknown write breaks
  that chain. Analysis never runs shaders to infer missing resources.
  Findings do not change exit status. Corrupt files yield errors and nonzero status,
  with further inspection only when the journal order is trustworthy.
  The scanner stops where packet lengths become untrustworthy, caps event probes
  and reports up to 1024 finding samples per submission. It cannot discover every
  instruction behind an undecodable program. A compiled Metal artifact can support
  work the built-in decoder flags.
* `--render` requires validated inputs and stops at the first error. Inspect
  `reason`, stage, offset and any address or operation in the error object.
  Earlier completed PNGs may remain after failure. Never count a partial run as
  a verified sequence. A successful compute, synchronization or blank flip can
  emit zero images. The `writes` list gives the guest address, byte count and
  CRC32 for each output range retained for later reads. It excludes display-only
  readbacks. Each completed image is an RGBA8 PNG named `frame-N.png`.
  An offline image does not establish live presentation.

## Integration and limits

The scoped hook takes a private copy after the runtime has copied guest commands,
before executing them. Call `ScopedCapture::submit` at that point, forward the exact
timestamp samples through `clock`, then call `retire` only after success.
Record graphics suspension serials with `suspend`. Call `finish` on normal and
handled failure exits. The live runtime remains responsible for VideoOut, worker
scheduling and retirement. No host handles or register pointers are restored.

The design follows AnyPS5 revision `7251c7a862859da6026950850db2287ae027ba14`,
particularly AGC Execution's SubmissionCapture, FrameCapture and Pm4 code and
the RDNA instruction family decoder. The local implementation retains the existing
PS5S codec, guest mapping checks, register reducers and Metal pipelines.

* `stream.ps5gpu` v1 orders submissions, suspension, clock and retirement events.
  The final record checks the submission count and journal CRC. Per-queue serials
  may start mid-run. Each numbered directory holds a v1 `frame.ps5s` and a
  `ranges.bin` with little-endian 64-bit extra and missing counts, address/length
  pairs and inline data for extra ranges. CRCs detect accidental corruption.
  Limits include 65,536 submissions, a 16 MiB journal, 4096 ranges per list
  and a 128 MiB resource read budget per submission.
* Capture follows known direct and indirect bindings, registered shader headers
  and code, vertex and index ranges, texture and target layouts, DMA and labels.
  Arbitrary shader pointers and unknown descriptor layouts require further work.
  A missing observation is never synthesized. Unsupported commands can require
  another capture once their dependencies are understood.
* Replay processes submissions serially. Completed linear pixel writes, indexed
  compute outputs, scratch and release labels can supply later reads. A newer
  intersecting observation invalidates that cached range. Cross-queue concurrency,
  arbitrary DMA, partial alias reconstruction and general tiled writeback are
  unsupported. Synchronization-only replay checks the scoped packet shapes,
  scratch ownership, wait values and clock consumption. It does not signal a
  host interrupt or present a blank surface.
* Live draw replay requires a supported observed batch or ordered frame with
  validated artifacts. The generated-only mixed and pixel fixture paths retain
  their origin checks. Large sidecars are available for analysis and range
  resolution, including indexed compute buffers larger than 4 MiB. Paths that
  require a self-contained v1 record still enforce its size and resource-count
  limits.
* Existing ordered captures require their original `registration.json` and
  `export/frame.json`, plus any associated backing files, `pack/pack.json`
  and storage proof required by the existing validation path. Keep the directory
  layout intact. The new capture hook does not compile arbitrary guest shaders.

## Verification

Run `ctest --test-dir build -R 'gpu.offline|gpu.rdna|runtime.scoped_resources' --output-on-failure`.
Generated inputs exercise cross-queue label reuse, clock and queue gaps, damaged
sidecars, valid file substitution, strict failure, shader diagnostics and PNG
equality with the legacy renderer. The `gpu.rdna.replay` test checks a 5 MiB
compute output consumed on a second queue, including unchanged padding. The
`gpu.rdna.pixel` test samples a prior Metal render target, checks newer CPU
observations take precedence and rejects a missing producer.

Local Animal Well sequences 1, 21, 963, 965 and 1621 each matched the corresponding
3840 × 2160 reference over all 33,177,600 decoded RGBA bytes. An isolated integration
build with scoped runtime revision `7e02e7c` restored a compatible 89-million-call
Pathless checkpoint. Offline replay consumed 12 submissions across two queues,
six suspensions and 24 timestamp samples. The 38 retained label writes matched
the addresses, byte counts and CRC32 values computed independently from the
command packets and recorded timestamps. There was one blank flip and no draw
before the guest stopped at an unresolved import. This verifies the capture
boundary and synchronization path only. Reaching that boundary depends on
the runtime services available in the capture build.
