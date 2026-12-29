"""Serial shader export service for a single private window session.

The parent supplies a full-duplex socket as stdin. Requests are P (projection)
or F (full), a decimal sequence and newline. Only one request is outstanding.
Replies are one byte. Each request keeps its own stderr/stdout and children
inherit /dev/null as stdin, never the control channel.
"""
import os
from pathlib import Path
import socket
import sys
import tempfile
import time
import traceback

from export_shader_projection import LiveExporter


def export(exporter, projected, seq):
    root = exporter.work.parent
    frame = (root / "projected" if projected else root) / seq
    if frame.resolve(strict=True) != frame:
        return False
    log = os.open(frame / "shader-export.log", os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        os.dup2(log, 1)
        os.dup2(log, 2)
    finally:
        os.close(log)
    started = time.monotonic_ns()
    try:
        exporter.build(frame, projected=projected)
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
    with socket.fromfd(0, socket.AF_UNIX, socket.SOCK_STREAM) as channel, \
            tempfile.TemporaryDirectory(prefix=".compiler-", dir=work) as scratch:
        with open(os.devnull, "r+b") as null:
            os.dup2(null.fileno(), 0)
        exporter = LiveExporter(work, Path(scratch))
        exporter.prepare()
        with channel.makefile("rb") as requests:
            while line := requests.readline(32):
                if (line[:1] not in (b"P", b"F") or not line.endswith(b"\n")
                        or not line[1:-1].isdigit()):
                    return
                try:
                    ok = export(exporter, line.startswith(b"P"), line[1:-1].decode("ascii"))
                except OSError:
                    ok = False
                channel.sendall(b"Y" if ok else b"N")


if __name__ == "__main__":
    main()
