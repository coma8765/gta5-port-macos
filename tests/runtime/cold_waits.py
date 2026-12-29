"""Check unlimited and bounded runs of the signed cold worker fixture."""
import subprocess
import sys

if __name__ == '__main__':
    p = subprocess.run(sys.argv[1:], text=True, capture_output=True, timeout=24)
    if p.returncode:
        sys.stderr.write(p.stderr)
        p.check_returncode()
    print(p.stdout, end='')
    for tag in ('ARM_DEADLINE', 'ARM_DUE'):
        rows = [tuple(map(int, line.split()[2:])) for line in p.stderr.splitlines()
                if line.startswith(tag + ' 1 ')]
        if len(rows) != 2 or rows[0][0]:
            raise RuntimeError(f'{tag} missing or unexpected timing checks {rows}')
        if tag == 'ARM_DEADLINE' and (not rows[0][1] or not rows[1][0] or rows[1][1]):
            raise RuntimeError(f'{tag} lost bounded control {rows}')
        print(tag, rows)
