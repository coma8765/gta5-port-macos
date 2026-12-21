"""Compile a generated perspective interpolation control through the pack lowering."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import unittest

from barycentric import fragment_module, plan, vertex_module
from frame_manifest import require
from metal_pack import run

VERTEX = """
OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %1 "main" %2 %3 %4
OpDecorate %2 BuiltIn VertexIndex
OpDecorate %3 Location 0
OpDecorate %4 BuiltIn Position
%5 = OpTypeVoid
%6 = OpTypeFunction %5
%7 = OpTypeInt 32 1
%8 = OpTypeFloat 32
%9 = OpTypeVector %8 4
%10 = OpTypePointer Input %7
%11 = OpTypePointer Input %9
%12 = OpTypePointer Output %9
%2 = OpVariable %10 Input
%3 = OpVariable %11 Input
%4 = OpVariable %12 Output
%1 = OpFunction %5 None %6
%13 = OpLabel
%14 = OpLoad %9 %3
OpStore %4 %14
OpReturn
OpFunctionEnd
"""

FRAGMENT = """
OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %1 "main" %2 %3
OpExecutionMode %1 OriginUpperLeft
OpName %2 "gl_BaryCoordKHR"
OpDecorate %2 Location 0
OpDecorate %3 Location 0
%4 = OpTypeVoid
%5 = OpTypeFunction %4
%6 = OpTypeFloat 32
%7 = OpTypeVector %6 3
%8 = OpTypeVector %6 4
%9 = OpTypePointer Input %7
%10 = OpTypePointer Output %8
%11 = OpConstant %6 1
%2 = OpVariable %9 Input
%3 = OpVariable %10 Output
%1 = OpFunction %4 None %5
%12 = OpLabel
%13 = OpLoad %7 %2
%14 = OpCompositeConstruct %8 %13 %11
OpStore %3 %14
OpReturn
OpFunctionEnd
"""


class TriangleBasisTest(unittest.TestCase):
    def test_phase_preserves_ordinal(self):
        vertex = {"outputs": []}
        fragment = {"inputs": [dict(location=0, scalar="float", width=32, components=3,
                                    metal_interpolation="center_perspective", per_vertex=False,
                                    name="gl_BaryCoordKHR")]}
        modules = set()
        for phase in range(3):
            settings = plan(vertex, fragment, [], 4, phase, 3)
            module = vertex_module(VERTEX, settings)
            modules.add(module)
            for start in (phase, phase + 3, phase + 2147483580):
                current = plan(vertex, fragment, [], 4, start, 12)
                self.assertEqual(vertex_module(VERTEX, current), module)
                for i in range(12):
                    self.assertEqual((start + i - current["basis_offset"]) % 3, i % 3)
            with self.assertRaisesRegex(ValueError, "invalid_barycentric_basis_offset"):
                vertex_module(VERTEX, dict(settings, basis_offset=phase + 3))
        self.assertEqual(len(modules), 3)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("output", type=Path)
    p.add_argument("helper", type=Path)
    p.add_argument("spirv_as", type=Path)
    p.add_argument("spirv_val", type=Path)
    p.add_argument("--metal", type=Path)
    args = p.parse_args()
    os.umask(0o077)
    out = args.output.resolve()
    out.mkdir()
    specs = dict(location=0, scalar="float", width=32, components=3, metal_interpolation="center_perspective",
                 per_vertex=False, name="gl_BaryCoordKHR")
    vertex, fragment = {"outputs": []}, {"inputs": [specs]}
    for topology, count in ((2, 6), (4, 5)):
        try:
            plan(vertex, fragment, [], topology, 1, count)
        except ValueError as error:
            require(str(error) == "barycentrics_require_nonindexed_triangle_list", "unexpected_topology_failure")
        else:
            raise ValueError("unsupported_topology_accepted")
    settings = plan(vertex, fragment, [], 4, 100, 6)
    require(settings["location"] == 1, "unexpected_control_varying_location")
    metal = args.metal or Path(run("xcrun", "--find", "metal"))
    air = []
    for stage, source in (("vertex", VERTEX), ("fragment", FRAGMENT)):
        patch = vertex_module if stage == "vertex" else fragment_module
        asm, spv, msl, abi, compiled = [out / f"{stage}.{suffix}" for suffix in ("spvasm", "spv", "metal", "json", "air")]
        asm.write_text(patch(source, settings))
        run(args.spirv_as.resolve(), "--target-env", "vulkan1.1", "--preserve-numeric-ids", asm, "-o", spv)
        run(args.spirv_val.resolve(), "--target-env", "vulkan1.1", spv)
        run(args.helper.resolve(), spv, stage, msl, abi)
        data = json.loads(abi.read_bytes())
        varyings = data["outputs" if stage == "vertex" else "inputs"]
        require(len(varyings) == 1 and varyings[0]["location"] == settings["location"], "invalid_control_linkage")
        run(metal, "-std=macos-metal2.3", f"-fmodules-cache-path={out/'module-cache'}", "-c", msl, "-o", compiled)
        air.append(compiled)
    run(metal.with_name("metallib"), *air, "-o", out/"generated.metallib")


if __name__ == "__main__":
    main()
