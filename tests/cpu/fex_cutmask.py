"""Check register-cut masking against unmasked state, accounting and coverage."""
import os
import subprocess
import sys

lengths = (2, 3, 8, 16, 31, 32, 33, 34, 65)


def run(mask, reg="1", fast="1", budget="1", literal="1", large="1", entry="1", share="0", region=None):
    env = dict(os.environ, PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1",
               PS5_FEX_MULTIBLOCK="1", PS5_FEX_COVERAGE="0", PS5_FEX_PROFIT="0",
               PS5_FEX_PREFIX_POLLS="1", PS5_FEX_AOT_CACHE="", PS5_FEX_CHECKED_PLAN="",
               PS5_FEX_FAST_GUARDS="1", PS5_FEX_ENTRY_FAST=entry, PS5_FEX_LARGE_REGIONS=large,
               PS5_FEX_GUARDLIT=literal, PS5_FEX_FASTCUT=fast, PS5_FEX_BUDGETREG=budget,
               PS5_FEX_REGCUT=reg, PS5_FEX_CUTMASK=mask, PS5_FEX_POLL_SHARE=share)
    if region is not None:
        env["PS5_FEX_REGION_POLL"] = region
    p = subprocess.run([sys.argv[1]], env=env, stderr=subprocess.PIPE, text=True, timeout=60)
    if p.returncode == 77:
        sys.exit(77)
    if p.returncode:
        sys.stderr.write(p.stderr)
        p.check_returncode()
    lines = p.stderr.splitlines()
    sites = [int(line.split()[1]) for line in lines if line.startswith("FEX_POLL_SHARE ")]
    if share == literal == fast == "1":
        if len(sites) != 1 or sites[0] <= 0:
            raise RuntimeError(f"missing cancellation address reuse {sites=}")
    elif sites:
        raise RuntimeError(f"unexpected sharing {sites=}")
    active = reg == fast == budget == "1"
    if (lines.count("FEX_ENTRY_FAST 1") != int(entry) or
            lines.count("FEX_REGCUT 1") != int(active) or
            lines.count("FEX_CUTMASK 1") != int(active and mask == "1")):
        raise RuntimeError(f"wrong cut mask activation {mask=} {reg=} {fast=} {budget=}")
    if region is not None:
        counts = [int(line.split()[1]) for line in lines if line.startswith("FEX_REGION_POLL ")]
        expected = region == mask == "1" and active
        if (len(counts) != int(region == "1") or
                (counts and counts[0] < 0) or (sum(counts) > 0) != expected):
            raise RuntimeError(f"wrong region poll activation {region=} {mask=} {active=} {counts=}")
        print(f"{region=} {mask=} {active=} {share=} translated guards={sum(counts)}")
    rows = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            r = list(map(int, line.split()[1:]))
            if r[0] in rows:
                raise RuntimeError(f"duplicate cut mask frame {r[0]}")
            rows[r[0]] = r[1], r[2], r[19], r[3], r[29], r[30]
    # Charged, native and Unicorn resumes for each isolated interval.
    expected = []
    for n in lengths:
        native = 3*n*(n+1)//2 + n*n
        expected.extend(((native+n, native, 0), (3+n, 3+n, 0)))
    expected.extend(((3, 3, 0), (7, 7, 0), (6, 4, 2), (5, 4, 0)))
    if set(rows) != set(range(len(expected)+1)):
        raise RuntimeError("missing cut mask samples")
    for i, wanted in enumerate(expected, 1):
        delta = tuple(b-a for a, b in zip(rows[i-1], rows[i]))
        if delta[:3] != wanted or not delta[3]:
            raise RuntimeError(f"{mask=} {reg=} {fast=} {budget=} {i=} {wanted=} got {delta}")
    return rows


for options in ({}, {"entry": "0"}, {"literal": "0", "large": "0"}, {"reg": "0"}, {"fast": "0"}, {"budget": "0"}):
    reference = run("0", **options)
    if reference != run("1", **options):
        raise RuntimeError(f"cut masking changed checked work {options=}")
    if "--poll-share" in sys.argv[2:]:
        for mask in ("0", "1"):
            if reference != run(mask, share="1", **options):
                raise RuntimeError(f"shared pointer changed accounting {mask=} {options=}")

    if "--region-poll" in sys.argv[2:]:
        for share in (("0", "1") if "--poll-share" in sys.argv[2:] else ("0",)):
            for mask in ("0", "1"):
                control = run(mask, share=share, region="0", **options)
                candidate = run(mask, share=share, region="1", **options)
                if control != candidate or control != reference:
                    raise RuntimeError(f"region polling changed accounting {mask=} {share=} {options=}")
