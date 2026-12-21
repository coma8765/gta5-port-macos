"""Export selected shader pairs in a private WindowExport workspace.

Only the reduced shader request is handed to the compiler. It carries its own
capture hash and never gets a live registration receipt or a storage proof.
The renderer validates the returned artifacts before using them on live draws.
"""
import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile


def publish(frame, bundle, report, digest):
    if (report["capture_sha256"] != digest or not report["draw_count"]
            or report["translated_pairs"] != report["draw_count"]):
        raise ValueError("partial or unrelated projected shader pack")
    if ((bundle / "storage-proof-candidates.txt").read_bytes().strip()
            or any((bundle / "storage-proofs").glob("*.json"))):
        raise ValueError("storage proof requires original capture")
    if any((frame / name).exists() or (frame / name).is_symlink() for name in ("export", "pack")):
        raise ValueError("projection already published")
    for name in ("export", "pack"):
        (frame / name).symlink_to(bundle / name, target_is_directory=True)


def run(work, frame):
    work = work.resolve(strict=True)
    frame = frame.resolve(strict=True)
    capture = frame / "frame.ps5s"
    if (work.name != "exporter" or frame.parent != work.parent / "projected"
            or capture.is_symlink() or not capture.is_file()
            or (work / "runs").is_symlink() or not (work / "runs").is_dir()):
        raise ValueError("projection outside private request workspace")
    spec = importlib.util.spec_from_file_location("inspector", work / "inspect_continuation_export.py")
    inspector = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(inspector)
    identity, _ = inspector.inspect_capture(capture)
    if identity["origin"] != 2 or str(identity["sequence"]) != frame.name:
        raise ValueError("wrong projected sequence")
    digest = identity["capture_sha256"]
    bundle = work / "runs" / f"projection-{digest}"
    # The pinned script admits the local artifact cache only for inputs whose
    # grandparent is the private request root. Keep this staging link separate
    # from both the original live capture and the publication directory.
    with tempfile.TemporaryDirectory(prefix=".projection-", dir=work.parent) as tmp:
        link = Path(tmp) / "frame.ps5s"
        os.link(capture, link)
        subprocess.run(["/bin/bash", str(work / "regenerate_frame_pack.sh"), str(link), bundle.name],
                       check=True)
    report = inspector.inspect_export(bundle, None)
    publish(frame, bundle, report, digest)


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workspace", type=Path)
    parser.add_argument("sequence_directory", type=Path)
    args = parser.parse_args()
    run(args.workspace, args.sequence_directory)
