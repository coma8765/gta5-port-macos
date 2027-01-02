"""Socket request harness and executable doubles for the worker's external tools."""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys

from archive_fixture import words
from frame_manifest import PRODUCER_REVISION, capture_draws, sha


def first_draw(data, out, fault):
    (origin, queue, sequence, pc), draws = capture_draws(data)
    digest = sha(data)
    # Use the first descriptor and fragment instruction from test_frame_export.submission.
    descriptor = struct.unpack_from("<3I", data, data.index(struct.pack("<QI", 0x6000, 32)) + 12) + (0,)
    fragment, = struct.unpack_from("<I", data, data.index(struct.pack("<QI", 0x50000, 80)) + 12)
    out.mkdir()
    rows = []
    for ordinal, (offset, count, first, vs, ps, _) in enumerate(draws, 1):
        draw = dict(packet_word_offset=offset, vertex_count=count, first_vertex=first)
        row = dict(draw, ordinal=ordinal, vertex_guest_entry=vs, fragment_guest_entry=ps,
                   status="available", missing_or_unsupported_inputs=[])
        for stage, model, entry in (("vertex", 0, vs), ("fragment", 4, ps)):
            # Header and OpEntryPoint only. The validator and translator are doubles.
            module = words(0x07230203, 0x10300, fragment if model else 1, 2, 0,
                           0x5000f, model, 1, 0x6e69616d, 0)
            key = sha(module)
            (out / (key + ".spv")).write_bytes(module)
            name = f"{offset}-{stage}.json"
            request = sha(module + (b"" if model else words(*descriptor)))
            row[stage] = dict(guest_entry=entry, request_sha256=request, module=key + ".spv",
                              module_sha256=key, reflection=name)
            bindings = []
            if stage == "vertex" and not (fault == "binding" and ordinal == 2):
                bindings.append(dict(set=0, binding=0, kind=1, count=1, role=0, guest_descriptor=descriptor,
                                     buffer_read=[True], buffer_written=[False], buffer_atomic=[False],
                                     buffer_extent=[4], buffer_read_bound=[4], read_only=True))
                if ordinal == 2 and fault == "range":
                    bindings[0]["buffer_read_bound"] = [4096]
                if ordinal == 2 and fault == "unbounded":
                    bindings[0]["buffer_read_bound"] = [0]
                if ordinal == 2 and fault == "descriptor":
                    bindings[0]["guest_descriptor"] = []
            reflection = dict(version=2, stage=stage, guest_entry=entry, entry_point="main",
                              capture_sha256=digest, spirv_sha256=key, spirv_words=len(module) // 4,
                              draw=dict(draw, queue=queue, sequence=sequence), bindings=bindings,
                              push_constants=[], specialization=[], vertex_inputs=[], parameter_exports=[],
                              fragment_parameters=[], bda_abi_version=0, runtime_abi_version=14,
                              push_constant_offset_bytes=0)
            if fault == "reflection" and ordinal == 2:
                reflection["draw"]["sequence"] += 1
            (out / name).write_text(json.dumps(reflection))
        pair = sha((digest + row["vertex"]["request_sha256"] + row["fragment"]["request_sha256"]).encode())
        rows.append(dict(row, pair_id=pair, metal_translation_manifest=f"metal/{pair}.json"))
    if fault == "order":
        rows.reverse()
        rows[0]["ordinal"], rows[1]["ordinal"] = 1, 2
    if fault == "pair":
        rows[-1]["pair_id"] = "0" * 64
    if fault == "stage":
        rows[-1]["vertex"]["guest_entry"] = ps
    if fault == "incomplete":
        (out / rows[-1]["fragment"]["reflection"]).unlink()
    blocked = fault == "proof" or struct.pack("<QI", descriptor[0], 6 * 32) not in data
    if blocked:
        stage, reason = (("fragment_static_buffer", "unbounded_buffer_read") if fault == "proof"
                         else ("vertex_payload", "missing_range"))
        rows[-1].update(status="blocked_inputs", missing_or_unsupported_inputs=[
            dict(stage=stage, reason=reason, guest_address=descriptor[0], bytes=0)])
    manifest = dict(version=1, origin=origin, queue=queue, sequence=sequence, submit_pc=pc,
                    capture_sha256="0" * 64 if fault == "digest" else digest,
                    compiler_revision=PRODUCER_REVISION, spirv_target="vulkan1.1",
                    draw_count=2, compiled_pairs=2, available_pairs=2 - blocked,
                    draws_with_input_diagnostics=int(blocked), stage_compile_attempts=2,
                    unique_modules=2, draws=rows, rendered=False, presented=False)
    (out / "frame.json").write_text(json.dumps(manifest))
    return 3 if blocked else 0


def execute():
    name, args = Path(sys.argv[0]).name, sys.argv[1:]
    root = Path(os.environ["METAL_BIN_DIR"])
    fault = (root / "fault").read_text()
    with (root / "calls").open("a") as calls:
        print("headers" if "metal-header" in args else name,
              args[0] if args[0].startswith("--") else "run", file=calls)
    if name == "first_draw":
        assert args[0] == "--frame"
        return first_draw(Path(args[1]).read_bytes(), Path(args[2]), fault)
    if args == ["--revision"]:
        from metal_pack import CROSS_REVISION
        print(CROSS_REVISION)
    elif args == ["--version"]:
        print("fixture")
    elif args == ["-print-resource-dir"]:
        print(root / "resources")
    elif name == "translate_stage":
        _, stage, msl, abi = args[:4]
        resources = []
        if stage == "vertex":
            resources.append(dict(set=0, binding=0, type="storage_buffer", count=1,
                                  metal_index=0, needs_byte_size=False))
        Path(msl).write_text(f"{stage} void {stage}_main(" + ("device int* p [[buffer(0)]]" if resources else "") + ") {}")
        Path(abi).write_text(json.dumps(dict(entry_point=stage + "_main", inputs=[], outputs=[],
                                             resources=resources, push_constant=None, buffer_size_table_index=None)))
    elif name == "metal":
        Path(args[-1]).write_bytes(b"air:" + Path(args[-3]).read_bytes())
    elif name == "metallib":
        Path(args[-1]).write_bytes(b"MTLB" + Path(args[0]).read_bytes() + Path(args[1]).read_bytes())
    elif name == "metal-nm":
        for path in args[1:]:
            print(f"{path}: T vertex_main")
            if fault != "symbols":
                print(f"{path}: T fragment_main")
    elif name in ("spirv-val", "air-validate"):
        return int(fault == name)
    else:
        raise ValueError(name)


def install(work):
    apple = work / "Apple tools"
    (apple / "resources").mkdir(parents=True)
    (apple / "resources/metal_stdlib").write_text("header")
    (apple / "fault").touch()
    for tool in (work / "compiler-x86-build/first_draw", work / "metal-build/translate_stage",
                 *(work / "spirv-tools-build/tools" / name for name in ("spirv-as", "spirv-val", "spirv-dis")),
                 *(apple / name for name in ("metal", "metallib", "metal-nm", "air-validate"))):
        tool.parent.mkdir(exist_ok=True, parents=True)
        tool.write_text(f"#!{sys.executable} -B\nimport sys\nsys.path.insert(0, {str(Path(__file__).parent)!r})\n"
                        "from live_export_fixture import execute\nsys.exit(execute())\n")
        tool.chmod(0o700)
    return apple


@contextmanager
def worker(work, metal_bin):
    channel, child = socket.socketpair()
    script = Path(__file__).with_name("live_export_worker.py")
    with child:
        process = subprocess.Popen([sys.executable, "-E", "-s", "-B", script, work], stdin=child,
                                   env=dict(os.environ, METAL_BIN_DIR=str(metal_bin)), cwd=work)
    try:
        with channel:
            channel.settimeout(60)
            yield channel
    finally:
        if process.wait(timeout=10):
            raise subprocess.CalledProcessError(process.returncode, process.args)


def submit(channel, root, data, projected=False, fault=""):
    queue, sequence, pc = struct.unpack_from("<IIQ", data, 12)
    seq = sequence + (fault == "sequence")
    frame = (root / "projected" if projected else root) / str(seq)
    frame.mkdir(parents=True)
    (frame / "frame.ps5s").write_bytes(data)
    if not projected:
        dcb, count = struct.unpack_from("<QI", data, 32)
        receipt = dict(version=1, status="matched", submit_pc=pc, queue=queue, sequence=sequence,
                       capture_sha256="0" * 64 if fault == "receipt" else sha(data),
                       dcb_address=dcb, dcb_words=count)
        (frame / "registration.json").write_text(json.dumps(receipt))
        (frame / "ready").write_bytes(b"1\n")
    if fault == "foreign":
        (frame / "draw70-storage-proof.json").write_text(json.dumps(dict(capture_sha256=sha(b"foreign"))))
    channel.sendall(f"{'P' if projected else 'F'}{seq}\n".encode())
    return frame, channel.recv(1)
