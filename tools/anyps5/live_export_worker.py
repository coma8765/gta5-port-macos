"""Serial shader export service for a single private window session.

The parent supplies a full-duplex socket as stdin. Requests are P (projection)
or F (full), a decimal sequence and newline. Only one request is outstanding.
Replies are one byte. Each request keeps its own stderr/stdout and children
inherit /dev/null as stdin, never the control channel.
"""
import os
from pathlib import Path
import runpy
import socket
import sys
import time
import traceback

from export_shader_projection import run as project


def export(work, projected, seq):
    directory = work.parent / "projected" if projected else work.parent
    frame = directory / seq
    if frame.resolve(strict=True) != frame:
        raise ValueError("invalid shader request path")
    log = os.open(frame / "shader-export.log", os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        os.dup2(log, 1)
        os.dup2(log, 2)
    finally:
        os.close(log)
    started = time.monotonic_ns()
    try:
        if projected:
            project(work, frame)
        else:
            # Run the trusted handoff as a script, preserving its __main__
            # checks, argv and relative module imports across requests.
            script = work / "prepare_live_shader_handoff.py"
            sys.argv = [str(script), str(frame)]
            runpy.run_path(str(script), run_name="__main__")
    except SystemExit as exc:
        if exc.code not in (0, None):
            traceback.print_exc()
            return False
    except Exception:
        traceback.print_exc()
        return False
    finally:
        print(f"RT_EXPORT_HANDOFF pid={os.getpid()} elapsed_us={(time.monotonic_ns() - started) // 1000}",
              file=sys.stderr, flush=True)
        sys.stdout.flush()
        os.dup2(0, 1)
        os.dup2(0, 2)
    return True


def main():
    os.umask(0o077)
    work = Path(sys.argv[1]).resolve(strict=True)
    if work.name != "exporter":
        raise ValueError("invalid shader workspace")
    # Keep the bundled tool selection local to the exporter process.
    current = work / "apple-toolchain/mounted/Metal.xctoolchain/usr/metal/current/bin"
    if not os.environ.get("METAL_BIN_DIR") and current.is_dir():
        os.environ["METAL_BIN_DIR"] = str(current)
    sys.path.insert(0, str(work))
    with socket.fromfd(0, socket.AF_UNIX, socket.SOCK_STREAM) as channel:
        with open(os.devnull, "rb") as null:
            os.dup2(null.fileno(), 0)
        with channel.makefile("rb") as requests:
            while line := requests.readline(32):
                if (line[:1] not in (b"P", b"F") or not line.endswith(b"\n")
                        or not line[1:-1].isdigit()):
                    return
                try:
                    ok = export(work, line.startswith(b"P"), line[1:-1].decode("ascii"))
                except OSError:
                    ok = False
                channel.sendall(b"Y" if ok else b"N")


if __name__ == "__main__":
    main()
