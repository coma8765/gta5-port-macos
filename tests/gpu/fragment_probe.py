"""Exercise the controlled fragment probe with independent generated PS5S bytes."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


# GFX10.3 tests/gpu/interpolation.s
program = words(
    0xbfa00001, 0xbefc030c, 0xbeea047e, 0xbefe0a7e, 0xc8200400,
    0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
    0xf0800f08, 0x00400408, 0xc82c0100, 0xc8000300, 0xc8290001,
    0xc8310201, 0xc82d0101, 0xc8010301, 0xbf8c3f70, 0x1008090a,
    0x100a1705, 0x100c1906, 0x100e0f00, 0x5e120f06, 0x5e100b04,
    0xbefe046a, 0xf8001c0f, 0x00000908, 0xbf810000,
)


def submission(*, magic=0x34333231, missing=False, trim=0, fragment=program):
    header, code = 0x123400010000, 0x123400020000
    first, second = 0x100003000, 0x100004000

    def draw(table):
        return words(0xc0036300, table & 0xffffffff, table >> 32,
                     0x80000000, 2, 0xc0012d00, 6, 2)

    def registers(entry):
        return words(8, (entry >> 8) & 0xffffffff, 9, entry >> 40)

    # Only draw 1 has a matching registration. Neither the first draw nor
    # the start of the registered allocation holds the fragment under test.
    commands = draw(first) + draw(second)
    entry = registers(code + 256)
    metadata = bytearray(368)
    struct.pack_into("<IIQQ", metadata, 0, magic, 0x18, header + 96, code)
    struct.pack_into("<Q", metadata, 32, header + 152)
    struct.pack_into("<II", metadata, 64, len(metadata), 400)
    metadata[90], metadata[92] = 1, 2
    metadata[152:168] = entry
    resources = [(first, registers(code)), (second, entry), (header, metadata)]
    if not missing:
        allocation = (bytes([0xca]) * 256 + fragment).ljust(400, b"\xfe")
        resources.append((code, allocation[:400-trim]))

    data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, 1, 2, 1, 0x4000, len(resources)))
    data += struct.pack("<QI", 0x100000000, len(commands)//4) + commands
    data += bytes(24)  # no preselected vertex or fragment shader
    for address, payload in resources:
        data += struct.pack("<QI", address, len(payload)) + payload
    return data + words(zlib.crc32(data))


def run(*args, error=None):
    result = subprocess.run([sys.argv[1], *args], capture_output=True, timeout=15)
    if error is not None:
        if result.returncode != 1 or error not in result.stderr:
            raise RuntimeError((error, result.returncode, result.stderr))
    elif result.returncode == 77:
        sys.exit(77)
    elif result.returncode:
        raise RuntimeError((result.returncode, result.stderr))
    return result.stdout


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    source, output = root / "submission.ps5s", root / "probe.rgba"
    args = ("--submission", source)

    def reject(data, reason, index="1"):
        source.write_bytes(data)
        run(*args, index, output, error=reason)
        if output.exists():
            raise RuntimeError("rejected submission created output")

    run(*args, "0", output, error=b"submission unavailable")
    valid = submission()

    # Insert a reset after the final indirect SH table and before the
    # selected draw. Keep the PS5S length and checksum valid so the
    # resolver must reject the stale pair before creating an output.
    stale = bytearray(valid[:-4])
    command_count = struct.unpack_from("<I", stale, 40)[0]
    at = 44 + (command_count - 3) * 4
    stale[at:at] = words(0xc0001200, 9)
    struct.pack_into("<I", stale, 40, command_count + 2)
    reject(stale + words(zlib.crc32(stale)), b"missing_fragment_binding")

    for index in ("", "01", "+1", "-1", " 1", "1 ", "1x", "0x1", str(2**64)):
        reject(valid, b"invalid draw index", index)
    reject(valid, b"missing_draw", "2")
    reject(valid, b"missing_fragment_header", "0")
    reject(submission(magic=0), b"missing_fragment_header")
    reject(submission(missing=True), b"invalid_fragment_code")
    reject(submission(trim=4), b"invalid_fragment_code")
    reject(valid[:24], b"truncated_submission")
    reject(b"NOPE" + valid[4:], b"invalid_submission_magic")
    reject(valid[:-1], b"submission_crc_mismatch")
    reject(bytes(4 * 1024 * 1024 + 1), b"submission read failed or oversize")
    reject(submission(fragment=program.replace(words(0x5e100b04), words(0x5e100905))),
           b"unexpected RGBA routing")
    reject(submission(fragment=program.replace(words(0xbefc030c), words(0xbefc030d))),
           b"unsupported fragment bindings")
    run(*args, error=b"expected")
    run(*args, "1", output, "extra", error=b"expected")

    source.write_bytes(valid)
    binary, control = root / "fragment.bin", root / "control.rgba"
    binary.write_bytes(program)
    run(binary, control)
    run(*args, "1")
    report = run(*args, "1", output)
    if b"synthetic vertices and texture" not in report:
        raise RuntimeError("probe omitted the controlled input qualification")
    if len(output.read_bytes()) != 16 * 16 * 4 or output.read_bytes() != control.read_bytes():
        raise RuntimeError("captured fragment differs from raw entry control")
    output.write_bytes(b"preserve")
    run(*args, "1", output, error=b"cannot create new output")
    if output.read_bytes() != b"preserve":
        raise RuntimeError("probe overwrote existing output")
