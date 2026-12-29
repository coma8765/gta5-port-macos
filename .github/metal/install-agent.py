"""Install the trusted worker after staging the runtime and registering the runner."""
import os
from pathlib import Path
import plistlib
import subprocess

root = Path.home() / 'ps5-metal-ci'
label = 'io.ps5.metal'
plist = Path.home() / 'Library/LaunchAgents' / (label + '.plist')
plist.parent.mkdir(exist_ok=True)
plist.write_bytes(plistlib.dumps(dict(Label=label, KeepAlive=True, ThrottleInterval=5,
    ProgramArguments=['/usr/bin/python3', '-I', str(root/'runner/host.py')],
    StandardOutPath=str(root/'agent.log'), StandardErrorPath=str(root/'errors.log'))))
subprocess.run(['launchctl', 'bootstrap', 'gui/' + str(os.getuid()), plist], check=True)
