"""Pass bounded, public test counters to the PR reporter, even on failures."""
import json
import os
from pathlib import Path
import sys
import xml.etree.ElementTree as ET


def summary(path):
    cases = ET.parse(path).findall('.//testcase')
    failed = [case.attrib['name'] for case in cases
              if case.find('failure') is not None or case.find('error') is not None]
    skipped = sum(c.find('skipped') is not None or c.get('status') in ('notrun', 'disabled')
                  for c in cases)
    return dict(total=len(cases), failed=len(failed), skipped=skipped,
                names=[s[:100] for s in failed[:50]])


def main():
    path = Path(sys.argv[1])
    if not path.is_file():
        print('No results file. Check the earlier step log.')
        return
    if path.suffix == '.xml':
        data = summary(path)
        data['jit'] = 'jit_write_protection_unsupported' in path.read_text(errors='replace')
    else:
        data = json.loads(path.read_text())
        data.pop('files', None)
    with open(os.environ['GITHUB_OUTPUT'], 'a') as out:
        print('result=' + json.dumps(data, separators=(',', ':')), file=out)
    print(data)


if __name__ == '__main__':
    main()
