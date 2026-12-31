"""Derive the display names from the pinned decoder, avoiding numeric opcode assumptions."""
from pathlib import Path
import re
import sys

headers, direct, out = map(Path, sys.argv[1:])
declarations = (headers / "RdnaOpcode.hpp").read_text() + (headers / "RdnaInstruction.hpp").read_text()
with out.open("w") as dst:
    for group in ("RdnaOpcode", "RdnaInstructionFamily", "RdnaOperandKind"):
        body = re.search(r"enum class " + group + r"[^{}]*\{([^}]+)\}", declarations).group(1)
        fields = [x.strip() for x in body.split(",") if x.strip()]
        if not all(re.fullmatch(r"[A-Za-z_]\w*", f) for f in fields):
            raise ValueError("Unexpected decoder enumeration in " + group)
        print("static const char* name(" + group + " value) { switch(value) {", file=dst)
        for field in fields:
            print(f'case {group}::{field}: return "{field}";', file=dst)
        print('} return "Unknown"; }', file=dst)
        if group == "RdnaOpcode":
            opcodes = set(fields)
    # This is a source-level hint, never proof of missing RDNA ISA support.
    for stage in ("pixel", "vertex"):
        text = (direct / f"archive_{stage}.hpp").read_text()
        if stage == "pixel":
            text += (direct / "archive_pixel_inputs.hpp").read_text()
        tokens = set(re.findall(r"\b\w+\b", text)) & opcodes
        print(f"static bool mentioned_{stage}(RdnaOpcode op) {{ switch(op) {{", file=dst)
        for item in sorted(tokens):
            print(f"case RdnaOpcode::{item}:", file=dst)
        print("return true; default: return false; } }", file=dst)

        # The opt-in dependency scan also examines the stage's helper headers.
        # Preserve the original hint column in the standard analyzer.
        seen = set()
        pending = [direct / f"archive_{stage}.hpp"]
        while pending:
            path = pending.pop()
            if path in seen:
                continue
            seen.add(path)
            body = path.read_text()
            tokens.update(set(re.findall(r"\b\w+\b", body)) & opcodes)
            for helper in re.findall(r'^#include "(archive_\w+\.hpp)"', body, re.M):
                pending.append(direct / helper)
        print(f"static bool step_{stage}(RdnaOpcode op) {{ switch(op) {{", file=dst)
        for item in sorted(tokens):
            print(f"case RdnaOpcode::{item}:", file=dst)
        print("return true; default: return false; } }", file=dst)
