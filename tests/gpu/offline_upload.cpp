#include "offline_upload.hpp"
#include "offline_probe.hpp"
#include <iostream>

using namespace ps5::gpu;
namespace {
constexpr Address entry = 0x250000, target = 0x260000, source = 0x280000, constants = 0x290000;
constexpr Word end = 0xbf810000, wait_vm = 0xbf8c3f70, wait_lgkm = 0xbf8cc07f;
constexpr Word poison = 0x5b;

// A generated kernel for a packed 8x8x2 source. The channel permutation
// and cropped extent deliberately differ from a direct memory copy.
std::vector<Word> kernel() {
    std::vector<Word> code;
    auto emit = [&](Word w) { code.push_back(w); };
    auto alu = [&](Word op, Word dst, Word x, Word y, Word z = 0) {
        emit(op | dst);
        emit(x | (y << 9) | (z << 18));
    };
    auto add = [&](Word dst, Word x, Word y) { emit(0x4a000000 | (dst << 17) | (y << 9) | x); };
    emit(0xf4280606); emit(0xfa000000); // s[24:27]: width, height, depth, slice pitch
    alu(0xd7460000, 4, 16, 131, 256); // v4 = 8*gx + local X
    alu(0xd7460000, 5, 17, 131, 257);
    emit(wait_lgkm);
    emit(0x7d880000 | (5 << 9) | 25); // height > Y
    emit(0x7d880000 | (4 << 9) | 249); emit(0x06869618); // width > X, s22:23
    emit(0xbf0a0000 | (26 << 8) | 18); // gz < depth
    emit(0x8594807e); // s20:21 = SCC ? EXEC : 0
    emit(0x87941416); // s20:21 &= s22:23
    emit(0x87946a14); // s20:21 &= VCC
    emit(0xbeea2414); // EXEC &= s20:21
    const auto branch = code.size();
    emit(0xbf880000);
    emit(0x93131b12); // s19 = gz * slice pitch
    alu(0xd5690000, 9, 160, 261); // Y * 32
    alu(0xd7460000, 8, 260, 130, 265); // X * 4 + row
    add(8, 19, 8);
    alu(0xd76d0000, 6, 18, 128, 128); // Z
    for (Word i = 0; i < 4; ++i) {
        add(10, 131-i, 8);
        emit(0xe0002000); emit(0x8002000a | (i << 8)); // Load W,Z,Y,X
    }
    emit(wait_vm);
    emit(0xf0200f10); emit(4); // image_store v[0:3], v[4:6]
    code[branch] |= Word(code.size() - branch - 1);
    emit(end);
    return code;
}

SubmissionCapture fixture(bool tiled) {
    SubmissionCapture c{Origin::generated, 1, 1, 0x5000, {}, {}, {}, {}};
    c.commands = {0x10000, {
        0xc0037600, 0x207, 8, 8, 1,
        0xc0027600, 0x20c, Word(entry >> 8), 0,
        0xc0027600, 0x212, 0x402c00c1, 0xba0,
        0xc0107600, 0x240, Word(target >> 8), (60u << 20) | (tiled ? 0 : 3u << 30),
        tiled ? 0u : (7u << 14) | 1, tiled ? 0xa1b00facu : 0xa0000facu,
        tiled ? 0u : 1u, 0x700000, 0, 0,
        Word(source), 1<<16, 512, 0x5004, Word(constants), 16<<16, 1, 0x4dfac,
        0xc0031500, 1, 1, 3, 0x41}};
    Resource header{0x20000, std::vector<uint8_t>(328)};
    auto put = [&](size_t offset, auto value) {
        std::memcpy(header.bytes.data()+offset, &value, sizeof(value));
    };
    put(0, 0x34333231u);
    put(4, 0x18u);
    put(8, header.address + 96);
    put(16, entry);
    put(32, header.address + 152);
    put(64, 328u);
    put(68, 256u);
    header.bytes[92] = 2;
    put(152, std::array<Word, 4>{0x20c, Word(entry >> 8), 0x20d, 0});
    auto words = kernel();
    Resource code{entry, std::vector<uint8_t>(256, 0xcc)};
    std::memcpy(code.bytes.data(), words.data(), words.size()*4);
    std::array<Word,4> extent{tiled ? 1u : 7u, tiled ? 1u : 5u, tiled ? 1u : 2u, 256};
    Resource args{constants, std::vector<uint8_t>(16)};
    std::memcpy(args.bytes.data(), extent.data(), 16);
    Resource input{source, std::vector<uint8_t>(512)};
    for (Word i=0; i<512; ++i) input.bytes[i] = uint8_t(i + i/256);
    c.resources = {header, code, args, input, {target, std::vector<uint8_t>(tiled ? 65536 : 4096, poison)}};
    return c;
}

bool metal{};
Resource run(const SubmissionCapture& c) {
    return (metal ? offline_upload_metal : offline_upload)(c, offline::isolated_dispatch(c, c.commands.words.size()-5));
}

void inspect(const SubmissionCapture& c) {
    inspect_upload(c, offline::isolated_dispatch(c, c.commands.words.size()-5));
}

void reject(std::string_view reason, auto change, bool data_dependent = false) {
    auto c = fixture(false);
    change(c);
    // The inspector must reject invalid encodings, without dispatching
    // the shader even when the actual input values would fault.
    bool rejected = false;
    try { inspect(c); }
    catch (const Error& e) {
        if (reason != e.reason) throw;
        rejected = true;
    }
    if (rejected == data_dependent) throw std::runtime_error("incorrect upload preflight");
    try { run(c); }
    catch (const Error& e) {
        if (reason == e.reason) return;
        throw;
    }
    throw std::runtime_error("invalid upload accepted");
}

void replace(SubmissionCapture& c, Word op, Word replacement) {
    const auto words = kernel();
    auto it = std::ranges::find(words, op);
    if (it == words.end()) throw std::runtime_error("invalid fixture");
    std::memcpy(c.resources[1].bytes.data()+4*(it-words.begin()), &replacement, 4);
}
}

int main(int argc, char** argv) try {
    metal = argc == 2 && std::string_view(argv[1]) == "--metal";
    for (bool tiled : {true, false}) {
        const auto c = fixture(tiled);
        inspect(c);
        auto expected = c.resources.back();
        for (Word z=0; z<(tiled ? 1 : 2); ++z)
            for (Word y=0; y<(tiled ? 1 : 5); ++y)
                for (Word x=0; x<(tiled ? 1 : 7); ++x)
                    for (Word i=0; i<4; ++i)
                        expected.bytes[(8*z+y)*256+4*x+i] = c.resources[3].bytes[z*256+y*32+x*4+3-i];
        if (run(c) != expected) throw std::runtime_error("incorrect upload or modified padding");
    }
    reject("missing_range", [](auto& c) { c.resources.pop_back(); });
    reject("missing_upload_header", [](auto& c) { c.resources[0].bytes[90] = 1; });
    reject("unsupported_upload_instruction", [](auto& c) { replace(c,wait_vm,0xffffffff); });
    reject("undefined_upload_sgpr", [](auto& c) { replace(c,wait_lgkm,wait_vm); });
    reject("undefined_upload_vgpr", [](auto& c) { replace(c,wait_vm,wait_lgkm); });
    reject("unsupported_upload_buffer", [](auto& c) { c.commands.words[26] = 0; });
    reject("unsupported_upload_image", [](auto& c) { c.commands.words[18] ^= 1; });
    reject("upload_constant_bounds", [](auto& c) { replace(c,0xfa000000,0xfa000010); });
    reject("unsupported_upload_operand", [](auto& c) { replace(c,0x8002000a,0x8003000a); });
    reject("upload_source_bounds", [](auto& c) { c.commands.words[25] = 2; }, true);
    reject("upload_destination_bounds", [](auto& c) { c.commands.words[19] = 0; }, true);
    reject("invalid_upload_grid", [](auto& c) { c.commands.words[c.commands.words.size()-2] = 8192; });
    return 0;
} catch (const Error& e) {
    if (std::string_view(e.reason) == "metal_unavailable") return 77;
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
}
