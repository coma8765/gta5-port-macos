"""Compare two private readback directories from the same scoped checkpoint."""
import argparse
from pathlib import Path


def compare(reference: Path, candidate: Path) -> None:
    if reference.samefile(candidate):
        raise ValueError("choose distinct runs")
    names = {file.name for file in reference.glob("flip-*.ppm")}
    if not names or names != {file.name for file in candidate.glob("flip-*.ppm")}:
        raise ValueError("missing or different flip sequences")
    varied = 0
    for name in sorted(names):
        original = (reference / name).read_bytes()
        if original != (candidate / name).read_bytes():
            raise ValueError(f"pixel or header mismatch at {name}")
        magic, size, maximum, pixels = original.split(b"\n", 3)
        width, height = map(int, size.split())
        if (magic != b"P6" or maximum != b"255" or min(width, height) <= 0
                or len(pixels) != width * height * 3):
            raise ValueError(f"invalid readback at {name}")
        varied += pixels != pixels[:3] * (width * height)
    if not varied:
        raise ValueError("uniform frames alone cannot establish parity")
    print(f"Matched {len(names)} RGB frames including {varied} nonuniform frames")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    compare(**vars(parser.parse_args()))
