"""Verify ordered export against the packet stream and the paired entry point."""

import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

from frame_manifest import verify


def submission(sequence=12, capacity=6, color=0, *, omit_vertices=False):
    """Two automatic draws sharing generated GFX10 shaders and a V# table."""
    resources = {}
    for vertex, header, code in [(True, 0x2000, 0x30000), (False, 0x4000, 0x50000)]:
        if vertex:
            # Load the first descriptor via s[8:9], then two dwords for position.
            program = [0] * 64 + [0xf4080004, 0xfa000000, 0xbf8cc07f, 0xf4240100, 0xfa000000, 0xbf8cc07f,
                                  0x7e000204, 0x7e020205, 0x7e040280, 0x7e0602f2, 0xf80008cf, 0x03020100, 0xbf810000]
            regs = [0xc8, 0x301, 0xc9, 0x10000, 0x8a, 0x80012000, 0x8b, 8]
        else:
            # Export one packed color to MRT0.
            program = [0x7e0402f2 if color else 0x7e040280, 0x7e0602f2, 0x5e080503, 0x5e0a0702,
                       0xf8001c0f, 0x0504, 0xbf810000]
            regs = [8, 0x500, 9, 0x10000, 0xa, 0x20034000, 0xb, 4]
        # Relocated register and user data sections as in indexed_stage_request_test.cpp,
        # padded to the automatic draw registration sizes.
        program += [0] * ((200 if vertex else 20) - len(program))
        h = [0] * (94 if vertex else 92)
        h[:3] = [0x34333231, 0x18, header + 128]
        h[4], h[8], h[16], h[17] = code, header + 96, len(h)*4, len(program)*4
        h[22:32] = [(2 if vertex else 1) << 16, 4, *regs]
        h[32], h[43] = header + 184, 11
        h[46:52] = [0xffffffff] * 6
        if vertex:
            h[12], h[20] = header + 208, 2
            h[50:54] = [0xffff0000, 2, 0x00040000, 0x00040401]
        resources[header], resources[code] = h, program
        resources.setdefault(0xb000, []).extend(regs)

    resources[0x6000] = [0x7000, 32 << 16, capacity, 0x4dfac, 0x7010, 32 << 16, capacity, 0x38fac]
    if not omit_vertices:
        resources[0x7000] = [0] * 48
    resources[0x8000] = [0, 1]
    resources[0xa000] = [0x2d5, 0x02002000, 0x207, 0, 0x1b6, 0, 0x1b3, 0, 0x1b4, 0,
                         0x203, 0x10, 0x1c5, 4, 0x8f, 15, 0x8e, 15, 0x31c, 0x8028]
    resources[0xc000] = [0x242, 4, 0x24a, 0]
    commands = [0xc0001200, 9, 0xc004105c, 1, 0, 1, 0, 0,
                0xc0039f00, 0xa000, 0, 0x80000000, 10, 0xc0036300, 0xb000, 0, 0x80000000, 8,
                0xc0036400, 0xc000, 0, 0x80000000, 2, 0xc0047600, 0x8c, 0x6000, 0, 0x8000, 0,
                0xc0027600, 0xc, 33, 44] + [0xc0012d00, 6, 2] * 2
    data = struct.pack("<4sIIIIQI", b"PS5S", 1, 2, 1, sequence, 0x100, len(resources))
    data += struct.pack(f"<QI{len(commands)}I24x", 0x1000, len(commands), *commands)
    for address, words in sorted(resources.items()):
        data += struct.pack(f"<QI{len(words)}I", address, 4*len(words), *words)
    return data + struct.pack("<I", zlib.crc32(data))


def check_frame(exporter, capture, validator):
    env = dict(os.environ, ANYPS5_NO_SHADER_CACHE="1")
    data = capture.read_bytes()
    with tempfile.TemporaryDirectory() as work:
        out = Path(work) / "frame"
        command = [exporter.resolve(), "--frame", capture.resolve(), out]
        result = subprocess.run(command, env=env, capture_output=True)
        manifest = verify(data, out, validator.resolve())
        supported = manifest["draw_count"] > 0 and manifest["available_pairs"] == manifest["draw_count"]
        assert result.returncode == (0 if supported else 3)
        original = (out / "frame.json").read_bytes()
        assert subprocess.run(command, env=env, capture_output=True).returncode == 1
        assert (out / "frame.json").read_bytes() == original
        corrupted = Path(work) / "corrupted.ps5s"
        corrupted.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
        bad = Path(work) / "bad"
        assert subprocess.run([command[0], "--frame", corrupted, bad], env=env, capture_output=True).returncode == 1
        assert not bad.exists()
        first = manifest["draws"][0]
        if "pair_id" in first:
            pair = Path(work) / "pair"
            subprocess.run([command[0], "--pair", command[2], pair], env=env, check=True, capture_output=True)
            for stage in ("vertex", "fragment"):
                assert (pair / f"{stage}.spv").read_bytes() == (out / first[stage]["module"]).read_bytes()
                assert (pair / f"{stage}.json").read_bytes() == (out / first[stage]["reflection"]).read_bytes()
        print(f"verified draws={manifest['draw_count']} compiled_pairs={manifest['compiled_pairs']} "
              f"unique_modules={manifest['unique_modules']}")


def check_worker(tools):
    from export_shader_projection import metal_bin
    from live_export_fixture import submit, worker

    metal = metal_bin(tools)

    def request(channel, root, sequence, capacity, *, projected, hits):
        frame, reply = submit(channel, root, submission(sequence, capacity), projected=projected)
        log = (frame / "shader-export.log").read_text()
        assert reply == b"Y", log
        assert f"Metal artifact cache hits={hits} misses={3 - hits}" in log, log
        pack = json.loads((frame / "pack/pack.json").read_bytes())
        assert pack["translated_pairs"] == 2 and pack["unique_linked_libraries"] == 1
        assert pack["toolchain"]["validator_version"]
        for row in pack["draws"]:
            reflection = json.loads((frame / "export" / row["vertex"]["reflection_path"]).read_bytes())
            assert reflection["bindings"][0]["guest_descriptor"] == [0x7000, 32 << 16, capacity, 0]
            # AIR embeds the output path. Compare the linked artifact via the sidecar digest.
            for stage in ("vertex", "fragment"):
                result = row[stage]
                remap = result["binding_remap"]
                assert remap["translated_spirv_sha256"] == result.get("translated_spirv_sha256", result["module_sha256"])
                assert remap["msl_sha256"] == result["msl_sha256"]
                assert remap["spirv_cross_revision"] == pack["toolchain"]["spirv_cross_revision"]
                del row[stage]["air_sha256"]
        return pack

    def run(root, warm):
        work = root / "exporter"
        work.mkdir(parents=True)
        for name in ("compiler-x86-build", "metal-build", "spirv-tools-build"):
            (work / name).symlink_to(tools / name, target_is_directory=True)
        with worker(work, metal) as channel:
            if warm:
                request(channel, root, 12, 6, projected=False, hits=0)
            pack = request(channel, root, 13, 7, projected=True, hits=3 if warm else 0)
            if warm:
                bad, reply = submit(channel, root, submission(14, omit_vertices=True), projected=True)
                assert reply == b"N" and not (bad / "pack").exists() and not (bad / "export").exists()
                assert "vertex_payload" in (bad / "shader-export.log").read_text()
                check_frame(work / "compiler-x86-build/first_draw", root / "12/frame.ps5s",
                            work / "spirv-tools-build/tools/spirv-val")
            return pack

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        assert run(root / "shared", True) == run(root / "fresh", False)
    print("verified generated full and projected requests, descriptor change, reuse and fresh pack equivalence")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exporter", type=Path, nargs="?")
    parser.add_argument("capture", type=Path, nargs="?")
    parser.add_argument("validator", type=Path, nargs="?")
    parser.add_argument("--worker", type=Path, metavar="TOOL_ROOT", help="Exercise a clean worker with generated draws")
    args = parser.parse_args()
    os.umask(0o077)
    if not __debug__:
        parser.error("verification requires Python assertions")
    paths = args.exporter, args.capture, args.validator
    if args.worker and not any(paths):
        check_worker(args.worker.resolve(strict=True))
    elif not args.worker and all(paths):
        check_frame(*paths)
    else:
        parser.error("supply EXPORTER CAPTURE VALIDATOR or --worker TOOL_ROOT")


if __name__ == "__main__":
    main()
