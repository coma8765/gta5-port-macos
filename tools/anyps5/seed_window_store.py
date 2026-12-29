"""Index retained private shader requests for validated reuse by the live window.

Keep the source request directory, including its exporter workspace. The
window validates each candidate on import. The index is not a trust boundary.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile


def publish(directory, key, record):
    with tempfile.NamedTemporaryFile(dir=directory, delete=False) as tmp:
        tmp.write(record)
    os.replace(tmp.name, directory / key)


def seed(keys, index, requests, store):
    store.mkdir(mode=0o700, exist_ok=True)
    if store.is_symlink() or store.stat().st_uid != os.geteuid() or store.stat().st_mode & 0o077:
        raise ValueError("store must be private and owned by the current user")
    seen = {key for source in json.loads((index / "index.json").read_bytes())["sources"]
            for key in source["keys"]}
    sources = [p for p in requests.resolve().iterdir()
               if p.name.isdecimal() and (p / "frame.ps5s").is_file()
               and (p / "pack/pack.json").is_file() and (p / "export/frame.json").is_file()]
    sources.sort(key=lambda p: int(p.name))
    sources = [p.resolve(strict=True) for p in sources]
    if not sources or any("\n" in str(p) or "\r" in str(p) for p in sources):
        raise ValueError("expected completed request directories")
    frames = {str(p / "frame.ps5s"): p for p in sources}
    host = subprocess.check_output([keys, "--host"]).strip()
    if len(host) != 64 or set(host) - set(b"abcdef0123456789"):
        raise ValueError("invalid shader host identity")
    rows = subprocess.run([keys], input="".join(f"{p}\n" for p in frames),
                          text=True, capture_output=True, check=True).stdout.splitlines()
    record = None
    count = 0
    for row in rows:
        if row.startswith("frame "):
            path = frames.pop(row[6:])
            digest = hashlib.sha256((path / "pack/pack.json").read_bytes()).hexdigest()
            pinned = False
            record = f"{digest}\n{path}".encode()
        else:
            _, key = row.split()
            if record is None or len(key) != 64 or set(key) - set("abcdef0123456789"):
                raise ValueError("invalid shader key")
            if key not in seen:
                if not pinned:
                    publish(store, "host-" + digest, host)
                    pinned = True
                publish(store, key, record)
                seen.add(key)
                count += 1
    if frames:
        raise ValueError("incomplete capture scan")
    print(f"Indexed {count} additional keys from {len(sources)} requests")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("keys", "index", "requests", "store"):
        parser.add_argument("--" + option, required=True, type=Path)
    seed(**vars(parser.parse_args()))
