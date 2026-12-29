"""Verify the exact CTest partition before relying on the M1 results."""
from pathlib import Path
import sys
import xml.etree.ElementTree as ET


def verify(manifest, xml):
    required = set(manifest.read_text().splitlines()) | {'cpu.cold_capability'}
    cases = ET.parse(xml).findall('.//testcase')
    actual = {c.attrib['name'] for c in cases}
    if not required or actual != required or len(cases) != len(required):
        raise ValueError(f'Physical test inventory mismatch: {sorted(actual ^ required)}')
    for case in cases:
        if case.get('status') != 'run' or any(case.find(tag) is not None for tag in ('error','failure','skipped')):
            raise ValueError(f"Physical test did not pass: {case.get('name')}")
        if case.get('name') == 'cpu.cold_capability':
            log = case.findtext('system-out', '')
            if 'simulated=0 supported=1 native=executed' not in log or 'simulated=1 supported=1 native=unavailable' not in log:
                raise ValueError('Missing native execution or fallback evidence')
    print(f'{len(cases)} M1 tests passed, including native JIT and checked fallback')


if __name__ == '__main__':
    verify(Path(__file__).with_name('physical-tests.txt'), Path(sys.argv[1]))
