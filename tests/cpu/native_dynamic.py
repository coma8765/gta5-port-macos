"""One combined owner graph with a pointer chase and an indexed byte copy."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
from native_graph import Graph, Block

base = 0x100000
fixed = 0x230000
# MOV RSI,[RSI], MOVZX EAX,[RSI+RCX], MOV [RDI+RCX],AL, MOV RBX,[RIP+d],
# DEC ECX, JNZ. The final load may fault after the committed byte store.
raw = '488b36 0fb6040e 88040f 488b1d ' + (fixed-base-17).to_bytes(4, 'little').hex() + ' ffc9 75eb'
blocks, spans, observed = arm.inventory([dict(pc=base, hex=raw, retired=1)], 1)
graph = Graph((0,), (Block(base, 6, 21, 'branch', (0,)),))
header = arm.emit(blocks, spans, observed, graphs=[graph], offsets={}, data_offsets=True,
                  arm_runtime=True, image_range=(base, 4096), state_transfer=True,
                  frame_offsets=True, edge_accounting=True, flag_flow=True)
Path(sys.argv[1]).write_text('\n'.join(header) + '\n')
