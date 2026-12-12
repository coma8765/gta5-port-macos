"""Original records with C1 packet boundaries. No downloaded input."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "experiments/gpu"))
from capture import decode, require

exe = sys.argv[1]
offsets = [0, 3, 12, 15, 32, 37, 42, 47, 53, 58, 61, 66, 71, 76, 81, 85, 88, 96]
words = []
memory = {}
for start, end in zip(offsets, offsets[1:] + [104]):
    opcode = 0x10
    payload = [0] * (end - start - 1)
    if start in (37, 66):
        opcode = 0x64
        payload = [start * 64, 1, 0x80000000, 3]
        for i in range(6):
            memory[(1 << 32) + start * 64 + i * 4] = 100 + i
    elif start in (47, 76):
        opcode = 0x76
        payload[:2] = [0x8c, 19 if start == 47 else 0]
    elif start in (58, 85):
        opcode = 0x2d
        payload = [6 if start == 58 else 3, 2]
    elif start in (88, 96):
        opcode = 0x49
    words.extend([0xc0000000 | (end - start - 2) << 16 | opcode << 8, *payload])

code = [0x7e0402ff, 1234]
result = decode(exe, words, memory, code)
packets = result["packets"]
require(len(words) == 104 and [p["offset"] for p in packets] == offsets, "boundaries")
require([(p["offset"], p["count"]) for p in packets if p["opcode"] == 0x2d]
        == [(58, 6), (85, 3)], "draws")
require([p["offset"] for p in packets if p["opcode"] == 0x49] == [88, 96], "releases")
require([p["value"] for p in packets if p.get("first_register") == 0x2c8c] == [19, 0], "writes")
require([p["pairs"] for p in packets if p["opcode"] == 0x64] == [list(range(100, 106))]*2, "tables")
require(result["shader"] == dict(op="V_MOV_B32", vdst=2, literal=1234), "shader")
base = (1 << 32) + 37 * 64
del memory[base]
missing = decode(exe, words, memory, code, 1)
require(missing["reason"] == "missing_range" and missing["offset"] == 37 and
        missing["address"] == base and missing["bytes"] == 24, "missing")
short = decode(exe, words[:-1], memory, code, 1)
require(short["reason"] == "truncated_packet" and short["offset"] == 96, "truncated")
