"""Lower validated AnyPS5 physical byte and dword reads to a bounded UMA heap."""
import argparse
from pathlib import Path
from sample_layers import convert


def lower(text):
    # Retain the actual page lookup, span checks and byte fallback. Table
    # entries contain offsets in the heap. Reserve word zero for invalid
    # offsets and reject the entire draw if the fault flag was raised.
    lines = text.splitlines()
    lines = [line for line in lines if line.strip()]
    tokens = [line.split() for line in lines]
    defs = {t[0]: t[2:] for t in tokens if len(t) > 2 and t[1] == '='}
    names = {t[2].strip('"'): t[1] for t in tokens if t[0] == "OpName"}

    def find(*op):
        return next(i for i, d in defs.items() if d == list(op))

    fault = names["fault_buffer"]
    pages = names["bda_pagetable"]
    block = defs[pages][1]
    if defs[fault] != defs[pages] or any(t[2:] == ["Binding", "63"] for t in tokens):
        raise ValueError("unknown table ABI")
    uint = find("OpTypeInt", "32", "0")
    byte = find("OpTypeInt", "8", "0")
    wide = find("OpTypeInt", "64", "0")
    boolean = find("OpTypeBool")
    ptr = find("OpTypePointer", "StorageBuffer", uint)
    zero, one, two, three, seven = (find("OpConstant", uint, str(x)) for x in (0,1,2,3,7))
    mask = next((i for i, d in defs.items() if d == ["OpConstant", uint, "255"]), "%byteMask")
    physical = {i: d[2] for i, d in defs.items() if d[:2] == ["OpTypePointer","PhysicalStorageBuffer"]}
    result = []
    skip = 0
    converted = 0
    function = None
    for pos, t in enumerate(tokens):
        if skip:
            skip -= 1
            continue
        if t in (["OpCapability", "PhysicalStorageBufferAddresses"],
                 ["OpCapability", "StorageBuffer8BitAccess"],
                 ["OpExtension", '"SPV_KHR_physical_storage_buffer"'],
                 ["OpExtension", '"SPV_KHR_8bit_storage"']):
            continue
        if t == ["OpMemoryModel", "PhysicalStorageBuffer64", "GLSL450"]:
            result.append("OpMemoryModel Logical GLSL450")
            continue
        if t[0] == byte or t[0] in physical:
            continue
        if t[:2] == ["OpName", pages]:
            result.append('OpName %heap "bda_heap"')
        if t[:3] == ["OpDecorate", pages, "Binding"]:
            result.extend(["OpDecorate %heap Binding 63", "OpDecorate %heap DescriptorSet 0",
                           "OpDecorate %heap NonWritable"])
        if t[0] == pages:
            result.append(f"%heap = OpVariable {block} StorageBuffer")
        if t[2:3] == ["OpFunction"]:
            if function is None and mask == "%byteMask":
                result.append(f"{mask} = OpConstant {uint} 255")
            function = t[0]
        # Only the atomic fault flag is consumed. Drop the compiler's
        # secondary diagnostic writes shared by multiple faulting lanes.
        if t[0] == "OpStore" and function == names.get("record_bda_fault"):
            if defs[t[1]][2] != fault:
                raise ValueError("unknown fault store")
            continue
        if t[2:3] != ["OpConvertUToPtr"]:
            result.append(lines[pos])
            continue
        kind, addr = physical[t[3]], t[4]
        load = tokens[pos+1]
        if kind not in (byte, uint) or load[1:] != ["=", "OpLoad", kind, t[0], "Aligned",
                                                   "1" if kind == byte else "4"]:
            raise ValueError("expected immediate aligned byte or word load")
        dest = load[0]
        skip = 1
        if kind == byte:
            conversion = tokens[pos+2]
            if conversion[1:] != ["=", "OpUConvert", uint, dest]:
                raise ValueError("expected byte extension")
            dest = conversion[0]
            skip = 2
        prefix = f"%read{pos}_"
        code = f"""
@size = OpArrayLength {uint} %heap 0
@bytes = OpShiftLeftLogical {uint} @size {two}
@limit = OpUConvert {wide} @bytes
@fits = OpULessThan {boolean} {addr} @limit
@low = OpUConvert {uint} {addr}
@index = OpShiftRightLogical {uint} @low {two}
@nonzero = OpINotEqual {boolean} @index {zero}
@ok = OpLogicalAnd {boolean} @fits @nonzero
@lane = OpBitwiseAnd {uint} @low {three}
"""
        valid = "@ok"
        if kind == uint:
            code += f"""@aligned = OpIEqual {boolean} @lane {zero}
@valid = OpLogicalAnd {boolean} @ok @aligned
"""
            valid = "@valid"
        code += f"""@safe = OpSelect {uint} {valid} @index {zero}
@error = OpSelect {uint} {valid} {zero} {three}
@flag = OpAccessChain {ptr} {fault} {zero} {seven}
@old = OpAtomicOr {uint} @flag {one} {zero} @error
@ptr = OpAccessChain {ptr} %heap {zero} @safe
"""
        if kind == byte:
            code += f"""@word = OpLoad {uint} @ptr
@shift = OpShiftLeftLogical {uint} @lane {three}
@shifted = OpShiftRightLogical {uint} @word @shift
{dest} = OpBitwiseAnd {uint} @shifted {mask}"""
        else:
            code += f"{dest} = OpLoad {uint} @ptr"
        result.append(code.strip().replace("@", prefix))
        converted += 1
    if not converted:
        raise ValueError("no physical reads")
    return "\n".join(result)+"\n"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools", type=Path)
    parser.add_argument("directory", type=Path)
    parser.add_argument("modules", type=Path, nargs="+")
    args = parser.parse_args()
    for module in args.modules:
        convert(module, args.directory, args.tools, lower)
