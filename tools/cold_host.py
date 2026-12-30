"""Eligibility and aggregate macOS telemetry for one locked cold build."""
from contextlib import contextmanager
import ctypes
import errno
import os
import resource
import subprocess
import threading
import time


POLICY = dict(machine='arm64', cpu='Apple M3 Pro', cores=12, memory_bytes=36 << 30,
              max_initial_load1=8, max_background_cores=2, require_ac=True,
              low_power=False, other_live_workers=0, pressure=1,
              max_swapin_bytes=16 << 20, max_swapout_bytes=0, sample_ms=100)


class Contaminated(ValueError):
    def __init__(self, report):
        super().__init__('ineligible cold build')
        self.report = report


_lib = ctypes.CDLL(None, use_errno=True)
_PROBE_ERRORS = (OSError, ValueError, KeyError, AttributeError, subprocess.SubprocessError)


def _sysctl(name, value):
    size = ctypes.c_size_t(ctypes.sizeof(value))
    if _lib.sysctlbyname(name, ctypes.byref(value), ctypes.byref(size), None, 0):
        raise OSError('missing host counter')
    return value.value


def hardware():
    def string(name):
        return _sysctl(name, ctypes.create_string_buffer(128)).decode()

    return dict(machine=os.uname().machine, os_build=string(b'kern.osversion'),
                model=string(b'hw.model'), cpu=string(b'machdep.cpu.brand_string'),
                cores=_sysctl(b'hw.physicalcpu', ctypes.c_uint()),
                memory_bytes=_sysctl(b'hw.memsize', ctypes.c_uint64()))


def _pressure():
    return _sysctl(b'kern.memorystatus_vm_pressure_level', ctypes.c_int())


def _tree():
    """Sum simultaneous physical footprints of descendants, excluding the monitor."""
    children = (ctypes.c_int * 256)()
    # Darwin sys/resource.h rusage_info_v0 has a UUID and ten uint64_t fields.
    usage = (ctypes.c_uint64 * 12)()
    count = footprint = 0
    parents = [os.getpid()]
    for parent in parents:
        n = _lib.proc_listchildpids(parent, children, ctypes.sizeof(children))
        if not 0 <= n < len(children):
            raise OSError('incomplete process tree')
        for pid in children[:n]:
            if _lib.proc_pid_rusage(pid, 0, ctypes.byref(usage)):
                if ctypes.get_errno() == errno.ESRCH:
                    continue  # Short-lived child exited between the two observations.
                raise OSError('unavailable process footprint')
            parents.append(pid)
            count += 1
            footprint += usage[9]  # ri_phys_footprint
    return count, footprint


def _cpu():
    # HOST_CPU_LOAD_INFO in mach/host_info.h, summed over all cores.
    ticks = (ctypes.c_uint32 * 4)()
    size = ctypes.c_uint32(4)
    if _lib.host_statistics(_lib.mach_host_self(), 3, ticks, ctypes.byref(size)) or size.value != 4:
        raise OSError('unavailable host CPU counters')
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return time.monotonic_ns(), round((usage.ru_utime + usage.ru_stime) * 1e9), ticks


def _usage(before, after):
    start, initial, old = before
    stop, final, new = after
    cpu_ns = final - initial
    user, system, idle, nice = [(a - b) % (1 << 32) for a, b in zip(new, old)]
    busy = user + system + nice
    if stop <= start or busy + idle == 0 or cpu_ns <= 0:
        raise ValueError('missing CPU samples')
    background = POLICY['cores'] * busy / (busy + idle) - cpu_ns / (stop - start)
    return dict(cpu_ns=cpu_ns, background_cores=max(0, background))


def _conditions():
    def output(*command):
        return subprocess.check_output(command, text=True, stderr=subprocess.DEVNULL, timeout=5,
                                       env={'LC_ALL': 'C', 'PATH': '/usr/bin:/bin:/usr/sbin:/sbin'})

    vm = {key: int(value.strip().rstrip('.')) * resource.getpagesize()
          for key, _, value in (line.partition(':') for line in output('/usr/bin/vm_stat').splitlines())
          if key in ('Swapins', 'Swapouts', 'File-backed pages')}
    power = dict(line.split() for line in output('/usr/bin/pmset', '-g').splitlines()
                 if line.strip().startswith('lowpowermode '))
    peers = subprocess.run(['/usr/bin/pgrep', '-x', 'ps5_live'], capture_output=True, timeout=5)
    if peers.returncode not in (0, 1):
        raise OSError('unavailable peer count')
    return dict(load1=os.getloadavg()[0], pressure=_pressure(),
                ac='AC Power' in output('/usr/bin/pmset', '-g', 'batt'),
                low_power=int(power['lowpowermode']), other_live_workers=len(peers.stdout.splitlines()),
                swapin=vm['Swapins'], swapout=vm['Swapouts'], file_backed=vm['File-backed pages'])


def _boundary(report, when):
    sample = _conditions()
    report['os_cache'][when + '_file_backed_bytes'] = sample.pop('file_backed')
    report[when] = sample
    bad = report['contamination']
    if sample['ac'] != POLICY['require_ac'] or sample['low_power'] != POLICY['low_power']:
        bad.append('power')
    for key in ('pressure', 'other_live_workers'):
        if sample[key] != POLICY[key] and key not in bad:
            bad.append(key)
    return sample


def _sample(report, stop):
    peak = report['before']['pressure']
    bad = report['contamination']
    try:
        while not stop.wait(POLICY['sample_ms'] / 1000):
            pressure = _pressure()
            peak = max(peak, pressure)
            if pressure != POLICY['pressure'] and 'pressure' not in bad:
                bad.append('pressure')
            count, footprint = _tree()
            report.update(samples=report['samples'] + 1,
                          peak_processes=max(report['peak_processes'], count),
                          peak_footprint_bytes=max(report['peak_footprint_bytes'], footprint))
    except Exception:
        # Thread exceptions cannot propagate through the caller's context.
        bad.append('sample_unavailable')
    finally:
        report['peak_pressure'] = peak


@contextmanager
def monitor():
    """Bracket only inspect and preparation in a dedicated benchmark process.

    The caller holds the exclusive lease. All probe subprocesses run outside
    the CPU interval so only reaped build descendants contribute child time.
    """
    bad = []
    report = dict(contamination=bad, os_cache=dict(treatment='unmanaged'),
                  samples=0, peak_processes=0, peak_footprint_bytes=0)
    try:
        machine = hardware()
        if any(machine[k] != POLICY[k] for k in ('machine', 'cpu', 'cores', 'memory_bytes')):
            bad.append('hardware')
        before = _boundary(report, 'before')
        if not 0 <= before['load1'] <= POLICY['max_initial_load1']:
            bad.append('load')
        if _tree()[0]:
            bad.append('other_children')
        start = _cpu()
    except _PROBE_ERRORS:
        bad.append('preflight_unavailable')
    if bad:
        raise Contaminated(report)

    stop = threading.Event()

    observer = threading.Thread(target=_sample, args=(report, stop))
    observer.start()
    try:
        yield report
    finally:
        stop.set()
        observer.join()
        try:
            report.update(_usage(start, _cpu()))
            if report['background_cores'] > POLICY['max_background_cores']:
                bad.append('background_load')
            if not report['peak_processes'] or not report['peak_footprint_bytes']:
                bad.append('no_process_observed')
            after = _boundary(report, 'after')
            report['peak_pressure'] = max(report['peak_pressure'], after['pressure'])
            for key in ('swapin', 'swapout'):
                delta = report[key + '_bytes'] = after[key] - before[key]
                if not 0 <= delta <= POLICY['max_' + key + '_bytes']:
                    bad.append(key)
        except _PROBE_ERRORS:
            bad.append('postflight_unavailable')
    # Keep the original exception and partial telemetry on a failed helper.
    if bad:
        raise Contaminated(report)
