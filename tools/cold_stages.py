"""Exclusive cold preparation wall time. Keep helper millisecond counters independent."""
from collections import Counter
import time


STAGES = ('startup', 'discovery', 'planning', 'data', 'executable', 'publish')


class Clock:
    """One serial timeline per helper. A stage may recur for each input image."""

    def __init__(self):
        self.events = []
        self.stage = 'startup'
        self.start = time.monotonic_ns()

    def mark(self, stage):
        if stage != self.stage:
            now = time.monotonic_ns()
            self.events.append([self.stage, self.start, now])
            self.stage, self.start = stage, now

    def finish(self):
        return [*self.events, [self.stage, self.start, time.monotonic_ns()]]


def reconcile(start_ns, stop_ns, events):
    """Sweep half-open spans, assigning overlaps once in budget order.

    Inspection and process creation precede the helper. Gaps after that
    belong to the preceding stage, including shutdown after publication.
    Gap and overlap durations are diagnostic subsets of the outer clock.
    """
    if type(start_ns) is not int or type(stop_ns) is not int or not 0 <= start_ns < stop_ns:
        raise ValueError('invalid outer clock')
    totals = dict.fromkeys(STAGES, 0)
    changes = [(stop_ns, 0, 'publish')]
    seen = set()
    for stage, begin, end in events:
        if (stage not in STAGES or type(begin) is not int or type(end) is not int
                or not start_ns <= begin < end <= stop_ns):
            raise ValueError('invalid stage interval')
        seen.add(stage)
        changes.extend(((begin, 1, stage), (end, -1, stage)))
    if not seen.issuperset(STAGES[1:]):
        raise ValueError('incomplete stage evidence')

    active = Counter()
    cursor, owner = start_ns, 'startup'
    gap = overlap = 0
    for at, change, stage in sorted(changes):
        duration = at - cursor
        count = active.total()
        if count and duration:
            owner = next(name for name in STAGES if active[name])
            if count > 1:
                overlap += duration
        else:
            gap += duration
        totals[owner] += duration
        cursor = at
        active[stage] += change
    return dict(stages_ns=totals, gap_ns=gap, overlap_ns=overlap)
