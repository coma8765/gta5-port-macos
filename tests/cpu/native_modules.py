"""Two owners with identical guest PCs and different executable contents."""
import hashlib
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_modules import package
from arm_native import emit, inventory
from native_graph import Block, Graph


def generate(path, value):
    pc = 0x200000
    # mov eax,[rip+data]; add eax,value; jmp next; jmp rdx
    code = bytes.fromhex('8b05faff0f0083c0') + bytes([value]) + bytes.fromhex('eb00ffe2')
    rows = [dict(pc=pc, hex=code[:11].hex(), retired=1),
            dict(pc=pc+11, hex=code[11:].hex(), retired=1)]
    graph = Graph((0,), (Block(pc, 3, 11, 'direct', (1,)),
                         Block(pc+11, 1, 2, 'indirect', ())))
    blocks, spans, observed = inventory(rows, len(rows))
    crossing = bytes.fromhex('b829000000')
    extra, _, _ = inventory([dict(pc=pc+4095, hex=crossing.hex(), retired=0)], 1)
    raw = code.ljust(4095, b'\0') + crossing
    header = emit(blocks, spans, observed, graphs=[graph], offsets={}, frame_offsets=True,
                  state_transfer=True, data_offsets=True, arm_runtime=True, compiled_services=True,
                  warm=[pc+11], image=(pc, raw), bridges=sorted(extra.items()))
    path.write_text('\n'.join(header) + '\n')


directory = Path(sys.argv[1])
programs = [directory / f'warm_{i}.hpp' for i in (1, 2)]
for i, header in enumerate(programs, 1):
    generate(header, i)
package(directory / 'warm_fixture.hpp', programs)
# A malformed build input whose checksum *does* match the synthetic host.
payload = bytearray((directory / 'warm_fixture-0.bin').read_bytes())
payload[92:96] = b'\xff' * 4  # First text offset after descriptor, plan and table counts.
(directory / 'warm_invalid.bin').write_bytes(payload)
digest = ','.join(map(str, hashlib.sha256(payload).digest()))
(directory / 'warm_invalid.hpp').write_text('constexpr std::array<uint8_t, 32> invalid{' + digest + '};\n')
