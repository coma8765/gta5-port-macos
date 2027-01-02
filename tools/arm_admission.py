"""Per-user admission for static preparation. Only aggregate costs and a private equality digest."""
from contextlib import contextmanager
from contextvars import ContextVar
import fcntl
import os
from pathlib import Path
import resource
import time
from typing import NamedTuple


WAIT_SECONDS = 3600
# Both __main__ and cold_audit's import of arm_prebuild use this context.
current = ContextVar('static_reservation', default=None)


def root():
    # TMPDIR, HOME and the build tree can differ between launchers.
    return Path('/private/tmp') / f'ps5-static-{os.getuid()}'


class AdmissionTimeout(TimeoutError):
    pass


def pause(deadline):
    if time.monotonic() >= deadline:
        raise AdmissionTimeout
    time.sleep(0.1)


def try_lock(stream):
    try:
        fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return True
    except BlockingIOError:
        return False


def stamp(stream):
    # Compare metadata for change only. All deadlines use monotonic time.
    return os.fstat(stream.fileno()).st_mtime_ns


def acquire(stream, deadline):
    # Publication owners mark completed work. The queue gate is never marked.
    previous = stamp(stream)
    while not try_lock(stream):
        observed = stamp(stream)
        if observed != previous:
            previous = observed
            deadline = time.monotonic() + WAIT_SECONDS
        pause(deadline)


def lock_file(path, private, *, create=False):
    flags = os.O_RDWR | os.O_NOFOLLOW | os.O_NONBLOCK
    if create:
        flags |= os.O_CREAT
    stream = os.fdopen(os.open(path, flags, 0o600), 'r+b', buffering=0)
    try:
        private(path, directory=False)
        return stream
    except BaseException:
        stream.close()
        raise


class Ticket(NamedTuple):
    number: int
    jobs: int
    cost: int
    cpus: int
    budget: int
    match: bytes = b''
    progress: int = 0

    def fits(self, earlier):
        # Count every earlier request, including waiters. Later arrivals
        # cannot repeatedly take the capacity needed by a queued job.
        if not earlier:
            return True
        prefix = [*earlier, self]
        return (sum(row.jobs for row in prefix) <= min(row.cpus for row in prefix)
                and sum(row.cost for row in prefix) <= min(row.budget for row in prefix))


def generation_peak():
    # Darwin reports bytes. Include the largest completed helper child.
    if os.uname().sysname != 'Darwin':
        return 0
    owner = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    children = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
    return owner + children if owner > 0 and children >= 0 else 0


class Reservation:
    def __init__(self, directory, private, result, match=None, capacity=None, publication=None):
        self.directory = directory
        self.stream = None
        self.private = private
        self.result = result
        self.path = None
        self.number = None
        self.match = match
        self.capacity = capacity
        self.publication = publication

    def progress(self):
        # Only completed stages or units count. Never refresh on a timer.
        os.utime(self.stream.fileno())
        if self.publication is not None:
            os.utime(self.publication.fileno())

    def live(self):
        # Only queue mutations take the gate. Probe other open descriptions
        # without waiting. A killed helper's children may still hold its lock.
        peers = []
        for path in list(self.directory.iterdir()):
            if path.suffix != '.job' or path == self.path:
                continue
            with lock_file(path, self.private) as peer:
                if try_lock(peer):
                    path.unlink()
                else:
                    match = peer.read(32)  # SHA-256 of the pre-display key
                    peers.append(Ticket(*map(int, path.stem.split('-')), match=match, progress=stamp(peer)))
        return sorted(peers)

    def enter(self, jobs=1, cost=0, cpus=1, budget=0):
        # The generation ticket stays exclusive until its owner can publish
        # a measured compiler reservation in place. Never yield FIFO position.
        start = time.monotonic()
        deadline = start + WAIT_SECONDS
        generation = self.number is None
        snapshot = None
        previous = None
        while True:
            probe = False
            with lock_file(self.directory / 'gate', self.private, create=True) as gate:
                acquire(gate, deadline)
                peers = self.live()
                if self.number is None:
                    self.number = peers[-1].number + 1 if peers else 1
                    self.path = self.directory / f'{self.number}-1-0-1-0.job'
                    self.stream = lock_file(self.path, self.private, create=True)
                    if not try_lock(self.stream):
                        raise RuntimeError('busy new reservation')
                earlier = [row for row in peers if row.number < self.number]
                if earlier:
                    # Watch the oldest blocker only. Relay its progress to
                    # coalescing callers while this key is itself queued.
                    head = (earlier[0].number, earlier[0].progress)
                    if previous is not None and head != previous:
                        deadline = time.monotonic() + WAIT_SECONDS
                        self.progress()
                    previous = head
                if cost:
                    ticket = Ticket(self.number, jobs, cost, cpus, budget)
                    if ticket.fits(earlier):
                        if self.match:
                            self.stream.write(self.match)
                        self.path = self.path.rename(self.directory / (
                            f'{self.number}-{jobs}-{cost}-{cpus}-{budget}.job'))
                        break
                elif not earlier:
                    break
                elif (generation and self.match and len(earlier) == 1
                      and earlier[0].cost and earlier[0].match == self.match):
                    # Use the matching compiler's measured inputs and peak.
                    # Keep our own ticket exclusive to later jobs
                    # until we check our actual headers and fresh capacity.
                    if snapshot is not None:
                        estimate = Ticket(self.number, earlier[0].jobs, earlier[0].cost,
                                          os.cpu_count() or 1, snapshot)
                        if snapshot and estimate.fits(earlier):
                            break
                    else:
                        # Probe outside the gate, then recheck ownership.
                        probe = True
            if probe:
                snapshot = self.capacity() // 2
            else:
                pause(deadline)
        self.result['admission_ms'] += (time.monotonic() - start) * 1000


@contextmanager
def reserve(private, result, *, match=None, capacity=None, publication=None):
    directory = root()
    directory.mkdir(mode=0o700, exist_ok=True)
    private(directory)
    job = Reservation(directory, private, result, match, capacity, publication)
    token = current.set(job)
    try:
        job.enter()
        job.progress()  # Admitted to generation.
        yield
    finally:
        current.reset(token)
        # Never unlock explicitly. Last close releases inherited reservations.
        # The next entrant reaps the empty ticket, even after SIGKILL.
        if job.stream is not None:
            job.stream.close()
