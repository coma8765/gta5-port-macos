"""Lower fixed-index MSAA fetches to integer layer fetches for supplied sample planes."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def lower(text):
    # The input is validated spirv-dis --raw-id --no-indent output. Only
    # rewrite the fetch-only profile. Never reinterpret filtered sampling,
    # multisample queries, stores, sparse operations or dynamic selectors.
    lines = text.splitlines()
    defs = {}
    for line in lines:
        t = line.split()
        if len(t) >= 3 and t[1] == "=":
            defs[t[0]] = t[2:]
    uint = next(i for i, op in defs.items() if op == ["OpTypeInt", "32", "0"])
    def vector(width):
        return next((i for i, op in defs.items() if op == ["OpTypeVector", uint, str(width)]), None)
    pair, triple = vector(2), vector(3)
    zero = next((i for i, op in defs.items() if op == ["OpConstant", uint, "0"]), "%lodZero")
    images = set()
    changes = {}
    for index, line in enumerate(lines):
        t = line.split()
        if not t:
            continue
        op = t[2] if len(t) >= 3 and t[1] == "=" else t[0]
        if not op.startswith(("OpImage", "OpSampledImage")):
            continue
        if op != "OpImageFetch" or len(t) != 8 or t[6] != "Sample":
            raise ValueError("requires sample-only image fetches")
        result, _, _, result_type, image, coord, _, sample = t
        source = defs[image]
        xy = defs[coord]
        selector = defs[sample]
        if (source[0] != "OpLoad" or defs[source[1]][2:] != ["2D","0","0","1","1","Unknown"]
                or defs[source[1]][0] != "OpTypeImage" or not pair
                or xy[:2] != ["OpCompositeConstruct", pair] or len(xy) != 4
                or selector[:2] != ["OpConstant", uint] or not 0 <= int(selector[2]) < 8):
            raise ValueError("unsupported image, coordinate or sample")
        images.add(source[1])
        name = f"%layerCoord{index}"
        changes[index] = (f"{name} = OpCompositeConstruct {triple or '%layerType'} {xy[2]} {xy[3]} {sample}\n"
                          f"{result} = OpImageFetch {result_type} {image} {name} Lod {zero}")
    if not changes:
        raise ValueError("no MSAA fetches")
    output = []
    for index, line in enumerate(lines):
        t = line.split()
        if t and t[0] in images:
            t[6:8] = ["1", "0"]  # Arrayed, MS
            line = " ".join(t)
        output.append(changes.get(index, line))
        if t and t[0] == uint:
            if not triple:
                output.append(f"%layerType = OpTypeVector {uint} 3")
            if zero == "%lodZero":
                output.append(f"%lodZero = OpConstant {uint} 0")
    return "\n".join(output) + "\n"


def convert(source, destination, tools, transform=lower):
    target = ["--target-env", "vulkan1.1"]
    def tool(name):
        return str(tools/name) if tools else name
    subprocess.run([tool("spirv-val"), *target, source], check=True)
    text = subprocess.check_output([tool("spirv-dis"), "--raw-id", "--no-header",
                                    "--no-indent", source], text=True)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)/"converted.spv"
        subprocess.run([tool("spirv-as"), *target, "--preserve-numeric-ids", "-o", path, "-"],
                       input=transform(text), text=True, check=True)
        subprocess.run([tool("spirv-val"), *target, path], check=True)
        # Keep compiler-owned runtime data paired with this invocation.
        files = [source.with_suffix(s) for s in (".push", ".data") if source.with_suffix(s).exists()]
        created = []
        try:
            for src in [*files, path]:
                out = destination/source.with_suffix(src.suffix).name
                with out.open("xb") as f:
                    created.append(out)
                    f.write(src.read_bytes())
        except Exception:
            for out in created:
                out.unlink()
            raise


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools", type=Path)
    parser.add_argument("directory", type=Path)
    parser.add_argument("modules", type=Path, nargs="+")
    args = parser.parse_args()
    for module in args.modules:
        convert(module, args.directory, args.tools)
