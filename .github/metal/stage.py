"""Package a trusted SSH benchmark build with a short capture range."""
from pathlib import Path
import re
import sys

source, build, dest = [Path(arg).resolve() for arg in sys.argv[1:]]
sys.path.insert(0, str(source/'tools'))
from ssh_bench import bundle

bundle(build, dest)
control = dest/'CTestTestfile.cmake'
control.write_text(control.read_text().replace('${CMAKE_CURRENT_LIST_DIR}', '$ENV{PS5_CONTROL_ROOT}'))
sampling = dest/'fixtures/sampling.profile'
data = re.sub(r'^sample .*\n', '', sampling.read_text(), flags=re.MULTILINE)
lines = data.splitlines()
lines.insert(2, 'sample 963 1010')
sampling.write_text('\n'.join(lines) + '\n')
