"""Check the signed production probe and the same guest with JIT support vetoed."""
import os
import plistlib
import re
import subprocess
import sys


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def verify_signature(exe):
    subprocess.run(['codesign', '--verify', '--strict', exe], check=True)
    info = subprocess.run(['codesign', '-dv', '--verbose=4', exe], check=True,
                          capture_output=True, text=True)
    require(re.search(r'CodeDirectory .*flags=0x[0-9a-f]+\([^)]*\bruntime\b', info.stderr),
            'missing hardened runtime')
    plist = subprocess.check_output(['codesign', '-d', '--entitlements', '-', '--xml', exe],
                                    stderr=subprocess.DEVNULL)
    require(plistlib.loads(plist) == {'com.apple.security.cs.allow-jit': True},
            'expected only the allow-jit entitlement')


def run(exe, simulated):
    verify_signature(exe)
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_EXPERIMENT_ARM_COLD='1', PS5_FEX_AOT_CACHE='', PS5_FEX_PRIMARY='1',
               PS5_FEX_CONTINUOUS='1', PS5_FEX_PREFIX_POLLS='1')
    result = subprocess.run([exe], capture_output=True, text=True, env=env, timeout=10)
    if result.returncode:
        sys.stderr.write(result.stderr)
        result.check_returncode()
    lines = result.stderr.splitlines()

    def row(tag):
        values, = [line.split()[1:] for line in lines if line.startswith(tag + ' ')]
        return values

    def fields(tag):
        return {k: int(v) for k, v in (pair.split('=') for pair in row(tag))}

    probe = fields('ARM_COLD_PROBE')
    supported = probe['supported']
    active = bool(supported and not simulated)
    require(supported in (0, 1) and probe['simulated'] == simulated and probe['active'] == active,
            'wrong probe or unexpected owner before guest execution')
    errors = [line for line in lines if line.startswith('ARM_COLD_UNAVAILABLE')]
    require(errors == ([] if active else ['ARM_COLD_UNAVAILABLE jit_write_protection_unsupported']),
            f'unexpected JIT diagnostic {errors}')
    cold, links = fields('ARM_COLD'), fields('ARM_COLD_LINKS')
    fex = list(map(int, row('FEX_FRAME')))
    frame, checked = map(int, row('ARM_CHECKED_CHARGES'))
    require(frame == cold['frame'] == links['frame'] == 1 and fex[:3] == [1, 16, 15]
            and fex[5] == fex[19] == 0 and fex[22] == 1, 'service or reference fallback mismatch')
    require(cold['checked'] == links['checked'] == fex[3], 'unaccounted checked attempts')
    if active:
        require(cold['charges'] == 15 and checked == fex[3] == 0 and links['invocations'] > 0
                and cold['compiled'] > 0 and cold['bytes'] > 0, 'native code did not execute')
    else:
        require(checked == 15 and fex[3] > 0 and links['owner_runs'] == links['invocations'] == 0
                and all(cold[k] == 0 for k in ('probes', 'entries', 'charges', 'compiled', 'bytes',
                                                'compile_ns', 'publish_ns')), 'unsafe checked recovery')
    status = 'executed' if active else 'unavailable'
    print(f'ARM_COLD_CAPABILITY simulated={int(simulated)} supported={supported} '
          f'native={status} checked_charges={checked}')
    return supported, active


def launch_native(active, command):
    # A failed signature, allocation or recovery check must still fail CTest.
    if not active:
        return 77
    sys.stdout.flush()
    os.execv(command[0], command)


if __name__ == '__main__':
    if sys.argv[1] == '--require-native':
        _, active = run(sys.argv[2], False)
        sys.exit(launch_native(active, sys.argv[3:]))
    host, _ = run(sys.argv[1], False)
    simulated_host, active = run(sys.argv[2], True)
    require(simulated_host == host, 'inconsistent host capability')
    require(launch_native(active, []) == 77, 'vetoed execution was not reported unavailable')
