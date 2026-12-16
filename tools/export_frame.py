"""Audit one local PS5S and export the verified offscreen Metal readback."""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import zlib


MAX_SUBMISSION_BYTES = 4 * 1024 * 1024  # src/gpu/submission.hpp


class ExportError(Exception):
    """A diagnostic safe to print without exposing private input."""


def run(tool, snapshot, *options):
    return subprocess.run([tool, "--submission", snapshot, *options],
                          capture_output=True, timeout=120, check=True)


def audit(directory, snapshot):
    report = run(directory / "gpu_draw_audit", snapshot).stdout.splitlines()
    if any(b"status=incomplete" in line.split() for line in report):
        raise ExportError("incomplete")
    summary = re.fullmatch(
        rb"audit=draw_dependencies status=checked draws=([1-9][0-9]*) dispatches=[0-9]+ "
        rb"fills=ok global_acquires=[0-9]+ range_acquires=[0-9]+ executed=false presented=false",
        report[-1] if report else b"")
    if not summary or int(summary[1]) != len(report) - 1:
        raise ExportError("invalid_audit")
    for index, line in enumerate(report[:-1], 1):
        if not line.startswith(f"draw={index} ".encode()):
            raise ExportError("invalid_audit")
    return len(report) - 1


def replay(directory, snapshot, draws, data):
    result = run(directory / "gpu_observed_metal", snapshot, "--verify")
    summary = re.fullmatch(
        rb"offscreen draws=([1-9][0-9]*) images=[1-9][0-9]* width=([1-9][0-9]*) "
        rb"height=([1-9][0-9]*) bytes=([1-9][0-9]*) presented=false "
        rb"origin=(generated|live) queue=([1-9][0-9]*) sequence=([1-9][0-9]*) "
        rb"passes=2 verified=true\n", result.stderr)
    if not summary:
        raise ExportError("invalid_replay")
    count, width, height, size = map(int, summary.group(1, 2, 3, 4))
    # Bind the renderer's identity to the bytes already validated by both tools.
    identity = (1 if summary[5] == b"generated" else 2, int(summary[6]), int(summary[7]))
    if (identity != struct.unpack_from("<III", data, 8) or count != draws or
            max(width, height) > 16384 or size != len(result.stdout) or size != width * height * 4):
        raise ExportError("replay_mismatch")
    evidence = "generated_control" if identity[0] == 1 else "offline_replay"
    return width, height, result.stdout, evidence


def png(width, height, rgba):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    stride = width * 4
    rows = b"".join(b"\0" + rgba[i:i + stride] for i in range(0, len(rgba), stride))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin-dir", required=True, type=Path)
    parser.add_argument("submission", type=Path)
    parser.add_argument("output", type=Path, help="new PNG path")
    args = parser.parse_args()
    directory = args.bin_dir.absolute()
    stage = "input"
    try:
        with args.submission.open("rb") as source:
            data = source.read(MAX_SUBMISSION_BYTES + 1)
        if len(data) > MAX_SUBMISSION_BYTES:
            raise ExportError("oversize")
        # Both tools must consume the same bytes even if the source changes.
        with tempfile.TemporaryDirectory() as private:
            snapshot = Path(private) / "submission.ps5s"
            snapshot.write_bytes(data)
            stage = "audit"
            draws = audit(directory, snapshot)
            stage = "replay"
            width, height, rgba, evidence = replay(directory, snapshot, draws, data)
        stage = "output"
        with tempfile.NamedTemporaryFile(dir=args.output.parent) as image:
            image.write(png(width, height, rgba))
            image.flush()
            os.link(image.name, args.output)  # Publish atomically without replacing existing files.
    except subprocess.CalledProcessError as error:
        if stage == "replay" and error.returncode == 77:
            print("stage=replay reason=metal_unavailable", file=sys.stderr)
            return 77
        print(f"stage={stage} reason=failed", file=sys.stderr)
        return 1
    except ExportError as error:
        print(f"stage={stage} reason={error}", file=sys.stderr)
        return 1
    except FileExistsError:
        print(f"stage={stage} reason=already_exists", file=sys.stderr)
        return 1
    except (OSError, ValueError, struct.error, subprocess.TimeoutExpired):
        print(f"stage={stage} reason=failed", file=sys.stderr)
        return 1
    print(f"evidence={evidence} presented=false width={width} height={height} draws={draws} verified=true")
    return 0


if __name__ == "__main__":
    sys.exit(main())
