"""Per-user admission for static preparation. No game or cache identifiers."""
from contextlib import contextmanager
from contextvars import ContextVar
import fcntl
import os
from pathlib import Path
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


def acquire(stream, deadline):
    while not try_lock(stream):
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

    def fits(self, peers):
        # Count every earlier request, including waiters. Later arrivals
        # cannot repeatedly take the capacity needed by a queued job.
        prefix = [peer for peer in peers if peer.number < self.number]
        if not prefix:
            return True
        prefix.append(self)
        return (sum(row.jobs for row in prefix) <= min(row.cpus for row in prefix)
                and sum(row.cost for row in prefix) <= min(row.budget for row in prefix))


class Reservation:
    def __init__(self, directory, private, result):
        self.directory = directory
        self.stream = None
        self.private = private
        self.result = result
        self.path = None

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
                    peers.append(Ticket(*map(int, path.stem.split('-'))))
        return sorted(peers)

    def enter(self, jobs=1, cost=0, cpus=1, budget=0):
        # Generation has no calibrated bound. Its zero budget is exclusive.
        # Rejoin at the tail for compilation so a waiting generator can
        # produce its own measured demand before small queues run together.
        start = time.monotonic()
        deadline = start + WAIT_SECONDS
        ticket = None
        while True:
            with lock_file(self.directory / 'gate', self.private, create=True) as gate:
                acquire(gate, deadline)
                peers = self.live()
                if ticket is None:
                    number = peers[-1].number + 1 if peers else 1
                    ticket = Ticket(number, jobs, cost, cpus, budget)
                    path = self.directory / ('-'.join(map(str, ticket)) + '.job')
                    if self.path is None:
                        self.stream = lock_file(path, self.private, create=True)
                        if not try_lock(self.stream):
                            raise RuntimeError('busy new reservation')
                    else:
                        self.path.rename(path)
                    self.path = path
                if ticket.fits(peers):
                    break
            pause(deadline)
        self.result['admission_ms'] += (time.monotonic() - start) * 1000


@contextmanager
def reserve(private, result):
    directory = root()
    directory.mkdir(mode=0o700, exist_ok=True)
    private(directory)
    job = Reservation(directory, private, result)
    token = current.set(job)
    try:
        job.enter()
        yield
    finally:
        current.reset(token)
        # Never unlock explicitly. Last close releases inherited reservations.
        # The next entrant reaps the empty ticket, even after SIGKILL.
        if job.stream is not None:
            job.stream.close()
