"""Serve one private indexed shader request queue with a single host worker."""

import argparse
import math
import os
from pathlib import Path
import re
import stat
import time

import indexed_pack


def directory(path, *, private=True):
    info = path.lstat()
    if (not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or
            info.st_mode & (0o077 if private else 0o022)):
        raise ValueError("unsafe shader directory")


def check_file(path, limit):
    info = path.lstat()
    if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or
            info.st_nlink != 1 or info.st_mode & 0o077 or not 0 < info.st_size <= limit):
        raise ValueError("invalid private request file")


def signal(request, name):
    fd = os.open(request / name, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    os.close(fd)


def export(args, request, translations):
    files = {entry.name for entry in request.iterdir()}
    if files - {"request.ready", "frame.ps5s", "ranges.bin"}:
        raise ValueError("unexpected shader request file")
    ready = request / "request.ready"
    check_file(ready, 10)
    counts = re.fullmatch(rb"(0|[1-9][0-9]{0,3}) (0|[1-9][0-9]{0,3})\n", ready.read_bytes())
    if not counts:
        raise ValueError("invalid shader request")
    draws, grids = map(int, counts.groups())
    if max(draws, grids) > 4096 or not (draws or grids):
        raise ValueError("invalid shader request counts")

    frame = request / "frame.ps5s"
    ranges = request / "ranges.bin" if "ranges.bin" in files else None
    check_file(frame, 4 << 20)
    if ranges is not None:
        check_file(ranges, (1024 << 20) + 16 + 32 * 4096)
    if indexed_pack.capture_digest(frame, ranges) != request.name:
        raise ValueError("shader input digest mismatch")
    # pack revalidates a private snapshot and publishes the directory atomically.
    indexed_pack.pack(argparse.Namespace(
        capture=frame, ranges=ranges, sha256=request.name, output=args.store / request.name,
        count=draws, grid_count=grids, first_draw=args.first_draw, spirv_val=args.spirv_val,
        translate_stage=args.translate_stage, batch_stream=args.batch_stream, translations=translations))


def serve(args):
    if not args.store.is_absolute() or not args.requests.is_absolute() or args.store == args.requests:
        raise ValueError("expected separate absolute store and request directories")
    directory(args.store, private=False)
    for tool in (args.first_draw, args.translate_stage, args.spirv_val):
        if not tool.is_absolute() or not tool.is_file() or not os.access(tool, os.X_OK):
            raise ValueError("expected absolute executable tool paths")
    completed = set()
    translations = indexed_pack.TranslationCache()
    deadline = time.monotonic() + args.idle_timeout
    while len(completed) < args.limit:
        # The live producer creates this directory and renames request.ready last.
        if os.path.lexists(args.requests):
            directory(args.requests)
            for request in sorted(args.requests.iterdir()):
                if request.name in completed:
                    continue
                if not re.fullmatch("[0-9a-f]{64}", request.name):
                    raise ValueError("invalid shader request directory name")
                directory(request)
                if not os.path.lexists(request / "request.ready"):
                    continue
                if any(os.path.lexists(request / name) for name in ("export.ready", "export.failed")):
                    raise ValueError("shader request already answered")
                try:
                    export(args, request, translations)
                except Exception:
                    signal(request, "export.failed")
                    raise
                signal(request, "export.ready")
                completed.add(request.name)
                deadline = time.monotonic() + args.idle_timeout
                if len(completed) == args.limit:
                    return
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return
        time.sleep(min(remaining, 0.05))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("--requests", "--store", "--first-draw", "--translate-stage", "--spirv-val"):
        parser.add_argument(flag, type=Path, required=True)
    parser.add_argument("--limit", type=int, default=1)
    parser.add_argument("--idle-timeout", type=float, default=60)
    parser.add_argument("--batch-stream", action="store_true",
                        help="compile extended input with a single first_draw invocation")
    args = parser.parse_args(argv)
    if args.limit < 1 or not math.isfinite(args.idle_timeout) or args.idle_timeout <= 0:
        parser.error("expected positive limit and finite positive idle timeout")
    try:
        serve(args)
    except Exception as exc:
        parser.exit(1, f"indexed_export_worker: {exc}\n")


if __name__ == "__main__":
    os.umask(0o077)
    main()
