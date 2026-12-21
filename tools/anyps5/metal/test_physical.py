"""Test logical heap byte/word fetches and fail-closed Metal fault handling."""
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from physical_reads import convert, lower
from test_draw import assemble, vertex
from test_outputs import STORE


def fixture():
    return vertex(0).replace("OpMemoryModel Logical", """OpCapability Int64
OpCapability PhysicalStorageBufferAddresses
OpCapability StorageBuffer8BitAccess
OpExtension "SPV_KHR_physical_storage_buffer"
OpExtension "SPV_KHR_8bit_storage"
OpMemoryModel PhysicalStorageBuffer64""").replace("OpDecorate %index", """OpName %table "bda_pagetable"
OpName %fault "fault_buffer"
OpDecorate %table DescriptorSet 0
OpDecorate %table Binding 59
OpDecorate %table NonWritable
OpDecorate %fault DescriptorSet 0
OpDecorate %fault Binding 60
OpDecorate %arr ArrayStride 4
OpMemberDecorate %block 0 Offset 0
OpDecorate %block Block
OpDecorate %index""").replace("%main = OpFunction", """%wide = OpTypeInt 64 0
%byte = OpTypeInt 8 0
%arr = OpTypeRuntimeArray %uint
%block = OpTypeStruct %arr
%ptr = OpTypePointer StorageBuffer %block
%word = OpTypePointer StorageBuffer %uint
%table = OpVariable %ptr StorageBuffer
%fault = OpVariable %ptr StorageBuffer
%bytePtr = OpTypePointer PhysicalStorageBuffer %byte
%uintPtr = OpTypePointer PhysicalStorageBuffer %uint
%u0 = OpConstant %uint 0
%u3 = OpConstant %uint 3
%u7 = OpConstant %uint 7
%u8 = OpConstant %uint 8
%w1 = OpConstant %wide 1
%expected = OpConstant %uint 256
%main = OpFunction""").replace("%pos = OpCompositeConstruct %v4 %x %y %zero %hi", """%n = OpArrayLength %uint %table 0
%entryPtr = OpAccessChain %word %table %u0 %u8
%offset = OpLoad %uint %entryPtr
%address = OpUConvert %wide %offset
%base = OpConvertUToPtr %uintPtr %address
%dword = OpLoad %uint %base Aligned 4
%next = OpIAdd %wide %address %w1
%part = OpConvertUToPtr %bytePtr %next
%b = OpLoad %byte %part Aligned 1
%v = OpUConvert %uint %b
%matchWord = OpIEqual %bool %dword %expected
%matchByte = OpIEqual %bool %v %one
%both = OpLogicalAnd %bool %matchWord %matchByte
%tableOk = OpUGreaterThan %bool %n %u8
%ok = OpLogicalAnd %bool %both %tableOk
%z = OpSelect %float %ok %zero %lo
%pos = OpCompositeConstruct %v4 %x %y %z %hi""")


def main(exe, tools):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        out = root/"out"
        out.mkdir()
        vs, ps = root/"v.spv", root/"p.spv"
        assemble(Path(tools)/"spirv-as", fixture(), vs)
        assemble(Path(tools)/"spirv-as", STORE, ps)
        convert(vs, out, Path(tools), lower)
        args = [exe, out/vs.name, ps, root]
        plan = subprocess.check_output([exe, "--plans", out/vs.name], text=True)

        def slot(name):
            return root/("vertex.buffer."+re.search(name+r"(\d+)>=", plan)[1])

        for offset, value in [(4,256), (4,257), (5,256), (16,256)]:
            slot("heap").write_bytes(struct.pack("<4I",0,value,0,0))
            slot("pages").write_bytes(struct.pack("<4I3Q2I",1,1,32,0,0,4,offset,1,0))
            r = subprocess.run(args, capture_output=True)
            if r.returncode == 77:
                sys.exit(77)
            if offset != 4:
                error = b"physical read fault" if offset == 5 else b"invalid physical read range"
                assert r.returncode and error in r.stderr and not r.stdout, r.stderr
                continue
            assert not r.returncode and len(r.stdout) == 1024, r.stderr
            for i, color in enumerate(struct.iter_unpack("<4f",r.stdout)):
                x,y = i%8,i//8
                assert color == ((x+.5,y+.5,0.,1.) if value == 256 and x+y < 7 else (0.,)*4)


if __name__ == "__main__":
    main(*sys.argv[1:])
