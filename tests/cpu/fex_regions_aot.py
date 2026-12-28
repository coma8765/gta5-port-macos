"""Generate the raw test image or check the synthetic static-region integration."""
from pathlib import Path
import os
import subprocess
import sys

# Guest base and sole seed 0x1700000. Each path through the loop takes 13 steps.
IMAGE = bytes.fromhex(
    "e810000000 4883c604 4883c704 83e901 75ee cc cc cc "  # CALL +21, advance, loop
    "8b16 e803000000 8907 c3 "                           # load, CALL +31, store, RET
    "83fa00 7403 01d0 c3 83f055 c3"                      # if zero XOR, else ADD
)


def service_fixture(binary, include):
    """Independent generated import program at 0x1800000, slot at +0x5000."""
    image = bytearray(b'\xcc' * 0x86)

    def rel32(start, opcode, target):
        end = start + 5
        image[start:end] = bytes([opcode]) + (target-end).to_bytes(4, 'little', signed=True)

    # The ordinary continuation observes R10. The second caller returns
    # directly to an uncompiled INT3. +0x40 is an alternate return word.
    for start in (0, 0x20, 0x60):
        rel32(start, 0xe8, 0x80)
    image[5:8] = bytes.fromhex('4c8916')               # mov [rsi],r10
    image[0x40:0x44] = bytes.fromhex('4c895608')      # mov [rsi+8],r10
    image[0x65:0x69] = bytes.fromhex('ffc9 75f7')     # dec ecx, jnz +0x60
    for start in (8, 0x26, 0x44, 0x69):
        rel32(start, 0xe9, 0x100)
    image[0x80:] = bytes.fromhex('ff25') + (0x5000-0x86).to_bytes(4, 'little')
    binary.write_bytes(image)

    # Guest-only setup and observation, outside the compiled spans. Load
    # and store all sixteen YMMs including their high halves with VMOVDQU.
    seed, dump = bytearray(), bytearray()
    for i in range(16):
        vex = bytes([0xc5, 0xfe if i < 8 else 0x7e])
        reg = (i % 8) << 3
        seed += vex + bytes([0x6f, 0x87 | reg]) + (32*i).to_bytes(4, 'little')
        dump += vex + bytes([0x7f, 0x86 | reg]) + (32+32*i).to_bytes(4, 'little')
    seed += bytes.fromhex('4d89ca 39d0 41ffe0')       # mov r10,r9; cmp eax,edx; jmp r8
    dump += bytes.fromhex('9c 59 cc')                 # pushfq; pop rcx; int3
    with include.open('w') as out:
        for name, raw in [('image', image), ('seed', seed), ('dump', dump)]:
            print(f'inline constexpr uint8_t service_{name}[] = {{' +
                  ','.join(map(str, raw)) + '};', file=out)


def check(mode, timing=True):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PS5_")}
    env.update(PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_FEX_MULTIBLOCK="1",
               PS5_FEX_PREFIX_POLLS="1", PS5_FEX_PROFIT="0", PS5_FEX_TIMING=str(int(timing)))
    if mode:
        env["PS5_FEX_EXPERIMENT_REGIONS"] = mode
    p = subprocess.run([sys.argv[1]], env=env, input=IMAGE, stderr=subprocess.PIPE)
    text = p.stderr.decode()
    if p.returncode:
        sys.stderr.write(text)
        p.check_returncode()
    rows = [line.split()[1:] for line in text.splitlines() if line.startswith("FEX_STATIC ")]
    totals = [line.split()[1:] for line in text.splitlines() if line.startswith("FEX_STATIC_TOTAL ")]
    if mode in (None, "0"):
        if rows or totals:
            raise RuntimeError("unexpected static activation")
        return
    if [r[0] for r in rows] != ["1", "2", "3", "4", "5", "6"] or any(r[1] != mode for r in rows):
        raise RuntimeError(f"bad static reports {rows}")
    previous = [0] * 8
    for seq, _, *values in rows:
        current = list(map(int, values))
        if any(a < b for a, b in zip(current, previous)) or (not timing and current[-1]):
            raise RuntimeError(f"bad cumulative counters {rows}")
        n, work, calls, returns, checks, partials, declines, ticks = current
        if seq == "1" and not (n and work and calls and returns):
            raise RuntimeError(f"no linked execution {rows}")
        if seq in ("2", "6") and work != previous[1]:
            raise RuntimeError(f"changed code or cancellation ran static code {rows}")
        if seq == "3" and work == previous[1]:
            raise RuntimeError(f"no restored execution {rows}")
        if mode == "native" and (checks or partials):
            raise RuntimeError(f"shadow checks on native path {rows}")
        previous = current
    if mode == "shadow" and not checks:
        raise RuntimeError(f"no checks {rows}")
    if totals != [[str(n), str(work), str(checks)]]:
        raise RuntimeError(f"bad totals {totals}")
    return n, work, calls, returns


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--fixture":
        Path(sys.argv[2]).write_bytes(IMAGE)
    elif len(sys.argv) == 5 and sys.argv[1::2] == ["--service-fixture", "--include"]:
        service_fixture(Path(sys.argv[2]), Path(sys.argv[4]))
    else:
        check(None)
        check("0")
        check("shadow")
        if check("native") != check("native", False):
            raise RuntimeError("timing changed static work")
