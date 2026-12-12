"""Opt-in pin verification and C1 cross-checks. Only reads public fixtures."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from urllib.request import urlopen

REV = "3a6f00df0c1cc35c6514290b6c4949769fce0b6a"
ROOT = f"https://raw.githubusercontent.com/mihawk-99/PS5_Vulkan/{REV}/"
SUBMISSION = "golden/c1-triangle/c1-triangle-1.json"
RUN = "golden/c1-triangle/run-1.json"
DIGESTS = {
    SUBMISSION: "72ff03a810c477de715a024854db042bdc347e597f684a49b4b896af32aa3ee0",
    RUN: "10c11c1b2d84efd7d893ad815ff34c32f421e45fc27f954d513601800a149444",
    "LICENSE": "3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986",
    "README.md": "ff973518a517cfb7214654e80f6d19f8ad3d64dde8bce2e9e529f7467348832d",
}


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def fetch(cache):
    cache.mkdir(parents=True, exist_ok=True)
    records = {}
    for name, digest in DIGESTS.items():
        dest = cache / Path(name).name
        if dest.exists():
            data = dest.read_bytes()
        else:
            with urlopen(ROOT + name, timeout=20) as response:
                data = response.read(1 << 20)
        require(hashlib.sha256(data).hexdigest() == digest, "digest_mismatch:" + name)
        if not dest.exists():
            dest.write_bytes(data)
        if name.endswith(".json"):
            records[name] = json.loads(data)
    manifest = dict(revision=REV, source=ROOT, repository_license="GPL-3.0-or-later",
                    sha256=DIGESTS)
    (cache / "provenance.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return records[SUBMISSION], records[RUN]


def snapshot(stages):
    # Chunk keys are byte offsets. Each group of eight hex digits is one dword.
    memory = {}
    for stage in stages:
        if stage["test"] != "c1-triangle":
            continue
        base = int(stage["address"], 16)
        for key, chunk in stage["chunks"].items():
            offset = int(key, 16)
            require(len(chunk) == 8 * stage["chunk_words"] and offset % 4 == 0 and
                    offset + len(chunk) // 2 <= int(stage["bytes"], 16), "bad_chunk")
            for i in range(0, len(chunk), 8):
                addr = base + offset + i // 2
                require(addr not in memory, "overlapping_snapshot")
                memory[addr] = int(chunk[i:i+8], 16)
    return memory


def decode(exe, words, memory, code, expected=0):
    tokens = [len(words), len(memory), *words]
    for pair in memory.items():
        tokens.extend(pair)
    run = subprocess.run([exe], input=" ".join(map(str, tokens + code)), text=True,
                         stdout=subprocess.PIPE, timeout=5)
    report = json.loads(run.stdout)
    require(run.returncode == expected, "unexpected_decode:" + report["reason"])
    return report


def verify(exe, cache):
    sub, run = fetch(cache)
    require(sub["source"] == run["source"] and sub["test"] == "c1-triangle" and
            dict(file=Path(SUBMISSION).name, test=sub["test"], label=sub["label"])
            in run["submissions"], "mismatched_run")
    words = [int(word, 16) for word in sub["words"]]
    require(len(words) == sub["dwords"] == 104, "word_count")
    memory = snapshot(run["stages"])
    # Candidate stage 1 shader pointer at +0x2010, cross-checked against
    # the program register pair in the same snapshot (+0x2060).
    addr = memory[0x200082010] | memory[0x200082014] << 32
    require(memory[0x200082060] == 8 and memory[0x200082064] << 8 == addr,
            "program_address")
    code = [memory[addr], memory[addr + 4]]
    report = decode(exe, words, memory, code)
    packets = report["packets"]
    require([p["offset"] for p in packets] ==
            [0, 3, 12, 15, 32, 37, 42, 47, 53, 58, 61, 66, 71, 76, 81, 85, 88, 96],
            "packet_boundaries")
    draws = [(p["offset"], p["count"]) for p in packets if p["opcode"] == 0x2d]
    releases = [p["offset"] for p in packets if p["opcode"] == 0x49]
    require(draws == [(58, 6), (85, 3)] and releases == [88, 96], "operations")
    table = packets[5]
    base = table["address"]
    require(base == 0x200076000 and table["pairs"] == [0x25b, 0x10080, 0x262, 0, 0x242, 4],
            "table_contents")
    writes = [(p["offset"], p["value"]) for p in packets if p.get("first_register") == 0x2c8c]
    require(writes == [(47, 0x30100), (76, 0)], "register_change")
    require(report["shader"] == dict(op="V_MOV_B32", vdst=0, literal=0x3f70f0f1), "shader_move")

    for address in range(base, base + 24, 4):
        del memory[address]
    missing = decode(exe, words, memory, code, 1)
    require(missing["reason"] == "missing_range" and missing["offset"] == 37 and
            missing["address"] == base and missing["bytes"] == 24, "missing_range_test")
    short = decode(exe, words[:-1], memory, code, 1)
    require(short["reason"] == "truncated_packet" and short["offset"] == 96, "truncation_test")
    report.update(last_stage="verified", draws=draws, releases=releases,
                  negative_cases=[missing, short], shader_address=addr)
    return report


if __name__ == "__main__":
    try:
        result = verify(sys.argv[1], Path(sys.argv[2]))
    except (ValueError, KeyError, OSError, subprocess.TimeoutExpired) as error:
        print(json.dumps(dict(schema_version=1, track="gpu", status="blocked" if
                              isinstance(error, OSError) else "fail", reason=str(error),
                              last_stage="capture_requested")))
        sys.exit(1)
    print(json.dumps(result))
