"""Check private Animal Well submissions against saved outputs and the next live inputs."""
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def replay(tool, root, sequence, expected, output):
    frame = root / str(sequence)
    check(digest(frame / "frame.ps5s") == expected["submission"], f"{sequence} wrong capture")
    registration = frame / "registration.json"
    check(digest(registration) == expected["registration"], f"{sequence} input receipt changed")
    manifest = frame / "export/frame.json"
    draws = json.loads(manifest.read_bytes())["draws"]
    writers = {d["packet_word_offset"]: d["fragment"]["module_sha256"] for d in draws}
    check(len(writers) == 105 and len(set(writers.values())) == 31, f"{sequence} shader inventory")
    destination = output / str(sequence)
    rgba = output / f"{sequence}.rgba"
    with rgba.open("xb") as stream:
        result = subprocess.run([tool, "--submission", frame / "frame.ps5s", "--ordered-frame",
                                 manifest, "--registration", registration, "--metal-pack",
                                 frame / "pack/pack.json", "--completion-dir", destination],
                                stdout=stream, timeout=60)
    if result.returncode == 77:
        sys.exit(77)
    result.check_returncode()
    completion = json.loads((destination / "completion.json").read_bytes())
    check(completion["status"] == "gpu_completed" and completion["sequence"] == sequence
          and completion["capture_sha256"] == expected["submission"], f"{sequence} completion")
    resources = {}
    for row in completion["resources"]:
        address = row["address"]
        data = (destination / row["file"]).read_bytes()
        check(address not in resources and len(data) == row["bytes"]
              and sha256(data).hexdigest() == row["sha256"], f"{sequence} invalid resource")
        resources[address] = data
        if row["writer"] == "draw":
            shader = writers[row["writer_packet_word_offset"]]
            print(sequence, shader[:12], row["format"], row["version"], row["sha256"])

    # Includes padding, so an incorrect load or a stray write outside the viewport fails.
    following = root / str(sequence + 1)
    receipt = json.loads((following / "registration.json").read_bytes())
    inputs = receipt["initial_attachments"]
    check(receipt["suspend_after_sequence"] == sequence and receipt["sequence"] == sequence + 1
          and len({r["address"] for r in inputs}) == len(inputs) == 6, f"{sequence} missing live inputs")
    for i, item in enumerate(inputs):
        data = (following / f"initial-attachment-{i}.tiled").read_bytes()
        check(sha256(data).hexdigest() == item["sha256"] and data == resources[item["address"]],
              f"{sequence} live tile mismatch at attachment {i}")

    # Full replay fingerprints are separate from the independent next-frame comparisons.
    total = sha256()
    for address, data in sorted(resources.items()):
        total.update(address.to_bytes(8, "little"))
        total.update(sha256(data).digest())
    check(len(resources) == 24 and total.hexdigest() == expected["resources"], f"{sequence} resource set")
    check(rgba.stat().st_size == 3840 * 2160 * 4 and digest(rgba) == expected["rgba"], f"{sequence} RGBA")


def intro(tool, frame):
    result = subprocess.run([tool, "--submission", frame / "frame.ps5s", "--ordered-frame",
                             frame / "export/frame.json", "--registration", frame / "registration.json",
                             "--metal-pack", frame / "pack/pack.json", "--storage-proof",
                             frame / "draw70-storage-proof.json"], stdout=subprocess.PIPE, timeout=60)
    if result.returncode == 77:
        sys.exit(77)
    result.check_returncode()
    check(sha256(result.stdout).hexdigest() ==
          "b26ecc68fba0feed8bad83bd3b2f6c31c45cd8412a11d0a8a1724197443ce0c1", "963 intro RGBA")


def main(tool, source, keep=None):
    cases = json.loads(Path(__file__).with_name("gameplay_replay.json").read_bytes())
    with tempfile.TemporaryDirectory() as temp:
        output = Path(temp)
        if keep:
            output = Path(keep)
            output.mkdir(mode=0o700)
        if (Path(source) / "963").is_dir():
            intro(tool, Path(source) / "963")
        for sequence, expected in cases.items():
            replay(tool, Path(source), int(sequence), expected, output)


if __name__ == "__main__":
    main(*sys.argv[1:])
