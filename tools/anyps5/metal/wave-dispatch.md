# Wave64 vertex capture

Use trusted [invocations](../archive-spirv.md) generated with
`--invocation --subgroup64` so saved EXEC covers both 32-bit words.
`--wave32` changes the guest profile. Apply [physical read lowering](physical-reads.md)
first when needed. Keep the push sidecar beside the final module.

```sh
gpu_replay --probe-vertex-wave vertex.spv
gpu_replay --probe-vertex-wave vertex.spv resources > vertices.bin
gpu_replay --probe-vertex-wave --self-test vertex_ballot.spv
gpu_replay --probe-vertex-wave --measure vertex_ballot.spv
```

The standalone wave_dispatch tool takes the same arguments after the
probe flag. With no resource directory the probe reports reflected output
offsets, stride and input slots on stderr. Supply vertex.buffer.N files
using those indices. The device must report 32 threads per SIMD group.
The probe captures one threadgroup of 64 vertices into shared buffer 28.
Compare position and each parameter at the reflected offsets in every
stride. Ignore padding and synthetic clip fields. A changed sentinel alone
only indicates a write. The capture does not feed a runtime raster stage.

The adapter recognizes specific MSL emitted by the pinned SPIRV-Cross.
Two SIMD groups reduce ballot bits separately and exchange results using
threadgroup scratch and barriers. Election, broadcast and selected gathers
require converged execution. Keep the accepted control flow and lane
selection patterns narrow because divergent barriers can hang a dispatch.
Recheck the generated source and rejection tests on compiler upgrades.

Use only the generated vertex_ballot fixture for timing. Each dispatch
checks both ballot masks over 1,024 groups of 64 lanes. After three warmups
the probe reports the median and 95th percentile of 31 command buffer GPU
durations in microseconds. Compilation and CPU validation are excluded.
