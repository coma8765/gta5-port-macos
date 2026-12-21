"""Check bounded compilation and native linkage independently of guest results."""
import os
import subprocess
import sys
import tempfile


def verify(large, link, prefix, profile="", selected=False, train=False):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_AOT_CACHE="", PS5_FEX_PROFIT="0", PS5_FEX_COVERAGE="0",
               PS5_FEX_TRAIN_EDGES=str(int(train)),
               PS5_FEX_HOT_REGIONS=profile, PS5_FEX_HOT_VERBOSE="1",
               PS5_FEX_PRIMARY="1", PS5_FEX_PREFIX_POLLS=str(prefix),
               PS5_FEX_LARGE_REGIONS=str(large), PS5_FEX_LINK_REGIONS=str(link))
    result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env,
                            timeout=20)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    frames, compiles = {}, {}
    for line in result.stderr.splitlines():
        if line.startswith("FEX_FRAME "):
            seq, charged, native, calls, _, fallback, *_ = map(int, line.split()[1:])
            if seq in frames:
                raise RuntimeError(f"duplicate frame {seq}")
            frames[seq] = charged, native, calls, fallback
        elif line.startswith("FEX_COMPILE "):
            seq, blocks, *_ = map(int, line.split()[1:])
            if seq in compiles:
                raise RuntimeError(f"duplicate compile record {seq}")
            compiles[seq] = blocks

    label = f"{large=} {link=} {prefix=} {selected=}"
    edges = {line for line in result.stderr.splitlines() if line.startswith("FEX_EDGE ")}
    expected = {"FEX_EDGE 190483 190489 36 40", "FEX_EDGE 19048c 19048f 36 36"}
    if (train and not expected <= edges) or (not train and edges):
        raise RuntimeError(f"{label} unexpected training profile {edges}")
    hot = {line for line in result.stderr.splitlines() if line.startswith("FEX_HOT_REGION ")}
    wanted = {f"FEX_HOT_REGION from={src} to={dst}" for src, dst in targets} if selected else set()
    if hot != wanted:
        raise RuntimeError(f"{label} unexpected selected edges {hot}")
    if (set(frames) != set(range(8)) or set(compiles) != set(frames) or
            "FEX_GUEST " not in result.stderr or
            ("FEX_PREFIX_POLLS 1" in result.stderr) != bool(prefix)):
        raise RuntimeError(f"{label} missing region profiles")

    # 160 ADDs occupy three 64-instruction translations or two capped at 128.
    # A new external caller needs its own translation but should reuse the
    # graph's secondary entry when published. A private successor requires
    # a new normal entry. Replacing text must drop both translations.
    published = link and not selected
    for seq, native, compiled in ((1, 160, 3-large), (2, 4, 1), (3, 4, 2-published),
                                  (4, 4, 0), (5, 2, 0), (7, 4, 2)):
        delta = tuple(b-a for a, b in zip(frames[seq-1], frames[seq]))
        generated = compiles[seq] - compiles[seq-1]
        if delta != (native+1, native, 1, 0) or generated != compiled:
            raise RuntimeError(f"{label} frame {seq} {delta=} {generated=} expected {native=} {compiled=}")
    print(f"{label} bounded regions, secondary entries and text invalidation passed")


targets = (("190403", "190409"), ("190483", "190489"), ("19048c", "19048f"),
           ("190503", "190505"), ("190508", "19050b"))
if "--hot" not in sys.argv:
    for large, link, prefix in ((0, 0, 0), (1, 0, 0), (0, 1, 0), (1, 1, 0), (1, 1, 1)):
        verify(large, link, prefix)
    sys.exit(0)

with tempfile.NamedTemporaryFile(mode="w") as profile:
    for src, dst in targets:
        profile.write(f"{src} {dst} 90 100\n")
    profile.flush()
    verify(1, 1, 1, profile.name, train=True)
    for prefix in (0, 1):
        verify(1, 1, prefix, profile.name, selected=True)

    for edge in ("190403 190409 89 100", "190403 190409 31 31", "190403 19040a 100 100",
                 "190403 190409 100 99", "190403 190409 90 100\ninvalid",
                 "190403 190409 90 100\n190403 190405 90 100"):
        profile.seek(0)
        profile.truncate()
        profile.write(edge + "\n")
        profile.flush()
        verify(1, 1, 1, profile.name)
