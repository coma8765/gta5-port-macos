"""Private immutable bytes for a static image's typed C++ Span table."""
from dataclasses import dataclass
import hashlib
from pathlib import Path


@dataclass(frozen=True)
class Payload:
    directory: Path
    base: int
    size: int
    sha256: str
    count: int

    @property
    def symbol(self):
        return f'ps5_spans_{self.base}'

    @property
    def source(self):
        return self.directory / 'span_data.s'

    @property
    def binary(self):
        return self.directory / 'spans.bin'

    def assembly(self):
        return (f'.section __DATA_CONST,__const\n.private_extern _{self.symbol}\n'
                f'_{self.symbol}:\n.incbin "spans.bin"\n')


def owner_flags(count):
    # Clang evaluates the entire constexpr array in one budget. Apple Clang
    # 21 needs six steps per libc++ pointer/length constructor. Allow headroom
    # for library changes, retaining the default for small tables.
    steps = min(32 * count, (1 << 32) - 1)
    return [f'-fconstexpr-steps={steps}'] if steps > 1 << 20 else []


def write(directory, base, spans):
    # Keep only a receipt after lowering this image. No second packed copy
    # and no padding for bytes in gaps between guest addresses.
    digest = hashlib.sha256()
    with (directory / 'spans.bin').open('xb') as stream:
        for _, data in spans:
            stream.write(data)
            digest.update(data)
        payload = Payload(directory, base, stream.tell(), digest.hexdigest(), len(spans))
    with payload.source.open('x') as source:
        source.write(payload.assembly())
    return payload
