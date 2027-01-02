"""Host accounting for one run (keep cold, warm, live and replay separate).

Pass title-scoped load_cases() results and compute rows from shaders.csv.
Programs and variants are inventory, never proof of execution. Only supply
observations from independently checked guest requests. The current manifests
alone cannot establish pipeline creation, execution, readbacks or zero bypasses.
"""

from dataclasses import dataclass
from typing import Optional

from cases import STAGES, Case, Variant
from frame_manifest import is_digest, require

TITLES = ("PL", "AW", "VS", "GTA")


@dataclass(frozen=True)
class Observed:
    """One guest submission. Use actual created pipeline identities and matched outputs."""
    pipelines: Optional[frozenset] = None
    executions: Optional[int] = None
    readbacks: Optional[int] = None
    bypasses: Optional[int] = None

    def check(self, limit):
        if self.pipelines is not None:
            require(isinstance(self.pipelines, frozenset) and all(
                isinstance(key, str) and key for key in self.pipelines), "invalid pipeline keys")
        for count in (self.executions, self.readbacks, self.bypasses):
            require(count is None or type(count) is int and count >= 0, "invalid count")
        require(self.executions is None or self.executions <= limit, "too many executions")
        require(not self.readbacks or self.executions, "readback without execution")


class RouteCounts:
    def __init__(self):
        self.inventory = {title: set() for title in TITLES}
        self.requests = {(title, kind): {} for title in TITLES for kind in ("graphics", "compute")}

    def _add(self, title, kind, identity, programs, variants, observed):
        require(title in TITLES, "unknown title")
        requests = self.requests[title, kind]
        require(identity not in requests, "duplicate request")
        requests[identity] = programs, variants, observed

    def graphics(self, title, case: Case, observed=Observed()):
        observed.check(case.draws)
        if case.projected:
            require(not observed.executions and not observed.readbacks, "projected request")
        elif observed.readbacks:
            require(observed.readbacks <= 1 + len(case.readback["targets"]), "extra readbacks")
        programs = {(v.stage, v.rdna) for v in case.variants}
        self._add(title, "graphics", case.inputs["frame.ps5s"], programs, case.variants, observed)

    def compute(self, title, row, *, dispatch=None, variant: Optional[Variant] = None,
                observed=Observed(), control=False):
        # A generated control cannot establish guest coverage, even on a digest match.
        if control:
            return
        require(title in TITLES, "unknown title")
        rdna = row["sha256"]
        require(row["stage"] == "compute" and is_digest(rdna), "invalid compute inventory")
        observed.check(1)
        if dispatch is None:
            require(observed == Observed() and variant is None, "missing dispatch identity")
            self.inventory[title].add(("compute", rdna))
            return
        require(is_digest(dispatch), "invalid dispatch identity")
        if variant is not None:
            require(variant.stage == "compute" and variant.rdna == rdna and
                    all(is_digest(d) for d in (variant.spirv, variant.msl, variant.bindings)) and
                    (variant.lowered_spirv == "" or is_digest(variant.lowered_spirv)),
                    "invalid compute variant")
        self._add(title, "compute", dispatch, {("compute", rdna)},
                  None if variant is None else {variant}, observed)

    def summary(self):
        """Count shared graphics work once. None means missing or incomplete evidence."""
        result = {title: {} for title in TITLES}
        for (title, kind), requests in self.requests.items():
            stages = STAGES if kind == "graphics" else ("compute",)
            rows = list(requests.values())
            programs = set().union(*(p for p, _, _ in rows))
            if kind == "compute":
                missing = self.inventory[title] - programs
                if missing:
                    programs.update(missing)
                    rows.append((missing, None, Observed()))
            variants = set().union(*(v for _, v, _ in rows if v is not None))
            complete = bool(rows) and all(v is not None for _, v, _ in rows)
            counts = {"stages": {}}
            for stage in stages:
                counts["stages"][stage] = dict(
                    programs=sum(s == stage for s, _ in programs) if rows else None,
                    variants=sum(v.stage == stage for v in variants) if complete else None)
            for field in ("pipelines", "executions", "readbacks", "bypasses"):
                values = [getattr(o, field) for _, _, o in rows]
                if not values or None in values:
                    counts[field] = None
                elif field == "pipelines":
                    counts[field] = len(set().union(*values))
                else:
                    counts[field] = sum(values)
            if counts["bypasses"] is None:
                known = sum(o.bypasses or 0 for _, _, o in rows)
                if known:
                    counts["minimum_bypasses"] = known
            result[title][kind] = counts
        return result
