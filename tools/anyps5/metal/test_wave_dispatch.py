"""Verify converged cross-SIMD elections and reject a divergent barrier."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def main(tool, assembler):
    source = Path(__file__).with_name('vertex_ballot.spvasm').read_text()
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / 'shader.spv'

        def probe(text, draw=False):
            subprocess.run([assembler, '--target-env', 'vulkan1.1', '-o', path, '-'],
                           input=text.encode(), check=True)
            validator = Path(assembler).with_name('spirv-val')
            if validator.exists():
                subprocess.run([validator, '--target-env', 'vulkan1.1', path], check=True)
            r = subprocess.run([tool, path, *([directory] if draw else [])], capture_output=True)
            if r.returncode == 77:
                sys.exit(77)
            return r

        vote = source.replace('%pos = OpCompositeConstruct %v4 %x %y %z %w', '''
%pair = OpCompositeConstruct %v2 %id %limit
%first = OpGroupNonUniformBroadcastFirst %v2 %scope %pair
%firstID = OpCompositeExtract %uint %first 0
%firstY = OpCompositeExtract %uint %first 1
%lsb = OpGroupNonUniformBallotFindLSB %uint %scope %n
%sum = OpIAdd %uint %firstID %firstY
%check = OpIAdd %uint %sum %lsb
%firstF = OpConvertUToF %float %check
%elected = OpGroupNonUniformElect %bool %scope
%selected = OpSelect %float %elected %z %w
%pos = OpCompositeConstruct %v4 %x %y %firstF %selected''').replace(
            '%mask = OpTypeVector', '%v2 = OpTypeVector %uint 2\n%mask = OpTypeVector')
        r = probe(vote, True)
        assert r.returncode == 0, r.stderr
        assert list(struct.iter_unpack('<4f', r.stdout)) == [
            (lane, 32, 74, 27 if lane else 31) for lane in range(64)]
        # The barrier inside a partial branch would deadlock a threadgroup.
        # Only ask for a plan here, never submit it to the GPU.
        divergent = source.replace('%m = OpGroup', '''OpSelectionMerge %join None
OpBranchConditional %a %then %join
%then = OpLabel
%m = OpGroup''').replace('OpReturn', 'OpBranch %join\n%join = OpLabel\nOpReturn')
        r = probe(divergent)
        assert r.returncode == 1 and b'nonuniform ballot' in r.stderr, r.stderr


if __name__ == '__main__':
    main(*sys.argv[1:])
