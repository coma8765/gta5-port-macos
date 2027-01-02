"""Discover graphics programs and resolve captured draws to their shader variants."""

import json
from pathlib import Path
import re
import sys
from typing import NamedTuple, Optional

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[2] / "tools/anyps5"))
from frame_manifest import is_digest, require
from metal_pack import STAGES


class Variant(NamedTuple):
    # Field order is also the on-disk draw-order digest format.
    stage: str
    rdna: str
    spirv: str
    lowered_spirv: str
    msl: str
    bindings: str

    @property
    def shader(self):
        return f"{self.stage}-{self.rdna[:12]}"


class Case(NamedTuple):
    sequence: int
    inputs: dict
    draws: int
    order: str
    variants: frozenset
    readback: Optional[dict]

    @property
    def key(self):
        return self.inputs["frame.ps5s"][:12]

    @property
    def projected(self):
        return self.readback is None

    def source(self, root):
        # A digest directory disambiguates captures with the same sequence.
        direct = root / self.key
        if direct.exists():
            return direct
        return (root / "projected" if self.projected else root) / str(self.sequence)


def read_object(path):
    def unique(pairs):
        result = dict(pairs)
        require(len(result) == len(pairs), f"{path.name} duplicate JSON key")
        return result

    return json.loads(path.read_bytes(), object_pairs_hook=unique)


def load_shaders(directory):
    shaders = {}
    seen = set()
    for path in sorted(directory.glob("*.json")):
        doc = read_object(path)
        require(doc.keys() == {"stage", "rdna", "variants"} and doc["stage"] in STAGES
                and is_digest(doc["rdna"]) and doc["variants"], f"{path.name} invalid shader")
        for name, outputs in doc["variants"].items():
            ref = f"{path.stem}/{name}"
            require(re.fullmatch(r"[a-z0-9_-]+", name) and
                    outputs.keys() - {"lowered_spirv"} == {"spirv", "msl", "bindings"}
                    and all(map(is_digest, outputs.values())), f"{ref} invalid variant")
            variant = Variant(doc["stage"], doc["rdna"], outputs["spirv"],
                              outputs.get("lowered_spirv", ""), outputs["msl"], outputs["bindings"])
            require(path.stem == variant.shader, f"{path.name} expected {variant.shader}.json")
            require(variant not in seen, f"{ref} duplicate variant")
            seen.add(variant)
            shaders[ref] = variant
    require(shaders, f"no shader files in {directory}")
    return shaders


def load_case(path, shaders):
    doc = read_object(path)
    require(doc.keys() - {"readback"} == {"sequence", "inputs", "draws", "order", "variants"}
            and type(doc["sequence"]) is int and doc["sequence"] > 0 and type(doc["draws"]) is int
            and doc["draws"] > 0 and is_digest(doc["order"]), f"{path.name} invalid frame")
    refs = doc["variants"]
    require(isinstance(refs, list) and len(set(refs)) == len(refs), f"{path.name} duplicate references")
    missing = set(refs) - shaders.keys()
    require(not missing, f"{path.name} unknown variants {sorted(missing)}")
    variants = frozenset(shaders[ref] for ref in refs)
    require({v.stage for v in variants} == set(STAGES), f"{path.name} missing stage")
    case = Case(doc["sequence"], doc["inputs"], doc["draws"], doc["order"], variants,
                doc.get("readback"))
    require("frame.ps5s" in case.inputs and all(map(is_digest, case.inputs.values()))
            and path.stem == case.key, f"{path.name} invalid capture identity")
    if case.projected:
        require("readback" not in doc and case.inputs.keys() == {"frame.ps5s"},
                f"{path.name} invalid projected inputs")
    else:
        files = case.inputs.keys() - {"frame.ps5s", "registration.json"}
        require("registration.json" in case.inputs and
                all(re.fullmatch(r"linear-sampled-[0-9]+[.]rgba", f) for f in files),
                f"{path.name} invalid replay inputs")
        result = case.readback
        require(result.keys() == {"width", "height", "rgba", "targets"} and
                all(type(result[k]) is int and result[k] > 0 for k in ("width", "height")) and
                is_digest(result["rgba"]) and result["targets"] and
                all(k.isdecimal() and is_digest(v) for k, v in result["targets"].items()),
                f"{path.name} invalid Metal expectations")
    return case


def load_cases(root=HERE):
    shaders = load_shaders(root / "shaders")
    cases = [load_case(path, shaders) for path in sorted((root / "frames").glob("*.json"))]
    require(cases, f"no frames in {root}")
    used = {variant for case in cases for variant in case.variants}
    unused = sorted(ref for ref, variant in shaders.items() if variant not in used)
    require(not unused, f"unreferenced variants {unused}")
    return sorted(cases, key=lambda case: case.sequence)


def select(cases, projected, shader=None):
    selected = [case for case in cases if case.projected == projected and
                (shader is None or any(v.shader == shader for v in case.variants))]
    mode = "projected" if projected else "Metal"
    require(selected, f"no {mode} captures for {shader or 'this suite'}")
    return selected
