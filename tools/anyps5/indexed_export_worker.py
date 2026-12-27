"""Serve one private indexed shader request queue with a single host worker."""

import argparse
import hashlib
import hmac
import json
import math
import os
from pathlib import Path
import re
import stat
import struct
import tempfile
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


class PrivateTranslations(indexed_pack.TranslationCache):
    """A single trusted worker may retain its validated translation LRU across exits."""

    _entry = struct.Struct("<32sII")

    def __init__(self, args):
        super().__init__()
        root = args.translation_cache
        if not root.is_absolute() or root.resolve() in (args.store.resolve(), args.requests.resolve()):
            raise ValueError("expected separate absolute translation cache directory")
        directory(root)
        self.path = root / "translations.v1"
        secret = os.environ.pop("PS5_INDEXED_TRANSLATION_KEY", "")
        if not re.fullmatch("[0-9a-f]{64}", secret):
            raise ValueError("expected a private 32-byte PS5_INDEXED_TRANSLATION_KEY in lowercase hex")
        self.secret = bytes.fromhex(secret)
        # The ordinary stage key already covers validator/translator paths
        # and bytes, SPIR-V, stage, target and ordered arguments. Include
        # the producer and host context across worker lifetimes as well.
        identity = [os.uname(), sorted(os.environ.items()), str(args.first_draw),
                    indexed_pack.digest(args.first_draw), indexed_pack.digest(Path(__file__)),
                    indexed_pack.digest(Path(indexed_pack.__file__))]
        self.prefix = hashlib.sha256(json.dumps(identity).encode()).digest()
        self.dirty = False
        if not os.path.lexists(self.path):
            return
        limit = 32 + self._max_bytes + self._entry.size * self._max_entries
        check_file(self.path, limit)
        with self.path.open("rb") as stream:
            data = stream.read(limit + 1)
        body = memoryview(data)[32:]
        if not body or len(data) > limit or not hmac.compare_digest(self.tag(body), data[:32]):
            raise ValueError("invalid translation cache authentication")
        while body:
            if len(body) < self._entry.size or len(self._entries) >= self._max_entries:
                raise ValueError("invalid translation cache header")
            key, msl, abi = self._entry.unpack_from(body)
            body = body[self._entry.size:]
            size = msl + abi
            if (not msl or not abi or size > len(body) or key in self._entries or
                    self._bytes + size > self._max_bytes):
                raise ValueError("invalid translation cache entry")
            self._entries[key] = bytes(body[:msl]), bytes(body[msl:size])
            self._bytes += size
            body = body[size:]

    def tag(self, body):
        mac = hmac.new(self.secret, b"indexed-translations-v1", hashlib.sha256)
        mac.update(body)
        return mac.digest()

    def identity(self, key):
        return hashlib.sha256(self.prefix + json.dumps(key, default=os.fspath).encode()).digest()

    def restore(self, key, metal, abi):
        return super().restore(self.identity(key), metal, abi)

    def remember(self, key, metal, abi):
        super().remember(self.identity(key), metal, abi)
        self.dirty = True

    def save(self):
        if not self.dirty or not self._entries:
            return
        body = bytearray()
        for key, (metal, abi) in self._entries.items():
            body.extend(self._entry.pack(key, len(metal), len(abi)))
            body.extend(metal)
            body.extend(abi)
        directory(self.path.parent)
        with tempfile.TemporaryDirectory(dir=self.path.parent) as work:
            scratch = Path(work) / "translations"
            with scratch.open("xb") as stream:
                os.fchmod(stream.fileno(), 0o600)
                stream.write(self.tag(body))
                stream.write(body)
            scratch.replace(self.path)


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
    translations = PrivateTranslations(args) if args.translation_cache else indexed_pack.TranslationCache()
    process_requests(args, translations)
    if args.translation_cache:
        translations.save()


def process_requests(args, translations):
    completed = set()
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
    parser.add_argument("--translation-cache", type=Path, help="private directory for authenticated translation reuse")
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
