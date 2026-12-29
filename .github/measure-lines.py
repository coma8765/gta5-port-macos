"""Union executable lines across Mach-O binaries, including uncalled probes."""
from collections import defaultdict
import json
from pathlib import Path
import re
import subprocess
import sys

ROOTS = ('src', 'include', 'apps', 'experiments')


def collect(stream, root, hits):
    file = None
    for line in stream:
        if line.startswith('SF:'):
            path = Path(line[3:].strip()).resolve()
            file = None
            if path.is_relative_to(root):
                rel = path.relative_to(root)
                if rel.parts[0] in ROOTS and 'tests' not in rel.parts:
                    file = str(rel)
        elif file and line.startswith('DA:'):
            n, count, *_ = line[3:].split(',')
            hits[file][int(n)] |= int(count) > 0


def added_lines(base, head, name):
    before = base / name
    if before.is_file() and before.read_bytes() == (head / name).read_bytes():
        return set()
    diff = subprocess.run(['git', 'diff', '--no-index', '--no-ext-diff', '--unified=0',
                           '--', before if before.exists() else '/dev/null', head / name],
                          stdout=subprocess.PIPE, text=True, errors='replace')
    if diff.returncode not in (0, 1):
        raise RuntimeError('Cannot determine changed lines')
    return {i for start, size in re.findall(r'^@@ -[0-9,]+ \+(\d+)(?:,(\d+))? @@', diff.stdout, re.M)
            for i in range(int(start), int(start) + int(size or 1))}


def totals(hits, base, root):
    covered = total = changed = tested = 0
    details = {}
    for name, lines in hits.items():
        covered += sum(lines.values())
        total += len(lines)
        if base:
            diff = added_lines(base, root, name) & lines.keys()
            changed += len(diff)
            tested += sum(lines[n] for n in diff)
            if diff:
                details[name] = {'total': len(diff), 'missed': sorted(n for n in diff if not lines[n])}
    if not total:
        raise ValueError('No project lines mapped')
    return dict(covered=covered, total=total, changed=changed, tested=tested, files=details)


def main():
    root, build, dest = [Path(s).resolve() for s in sys.argv[1:4]]
    base = Path(sys.argv[4]).resolve() if len(sys.argv) > 4 else None
    hits = defaultdict(lambda: defaultdict(bool))
    objects = []
    for path in build.rglob('*'):
        if (path.is_symlink() or not path.is_file() or not path.stat().st_mode & 0o111
                or set(path.relative_to(build).parts) & {'CMakeFiles', 'deps', 'fixtures', 'Testing'}):
            continue
        with path.open('rb') as binary:
            if binary.read(4) == b'\xcf\xfa\xed\xfe' and b'__llvm_covmap' in binary.read(32768):
                objects.append(path)
    mismatch = False
    for start in range(0, len(objects), 16):
        batch = objects[start:start+16]
        args = ['xcrun', 'llvm-cov', 'export', '-format=lcov', '-skip-functions',
                '-instr-profile', dest/'merged.profdata', batch[0]]
        for obj in batch[1:]:
            args.extend(['-object', obj])
        with (dest/'llvm.log').open('a') as log:
            with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=log, text=True) as proc:
                collect(proc.stdout, root, hits)
                if proc.wait():
                    raise RuntimeError('llvm-cov export failed, see llvm.log')
        mismatch |= 'mismatched data' in (dest/'llvm.log').read_text()
    report = totals(hits, base, root)
    excluded = dest/'excluded.txt'
    report['native_excluded'] = len(excluded.read_text().splitlines()) if excluded.exists() else 0
    report.update(mismatch=mismatch, binaries=len(objects), ctest=int((dest/'ctest-status').read_text()))
    (dest/'coverage.json').write_text(json.dumps(report))
    print(f"{len(objects)} binaries, {report['covered']}/{report['total']} lines covered")


if __name__ == '__main__':
    main()
