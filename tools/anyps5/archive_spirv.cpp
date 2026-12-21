// Diagnostic compilation of one unrelocated graphics archive record.
// No guest addresses are dereferenced. The context is a generated fixture.
#include "capture_request.hpp"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>

namespace fs = std::filesystem;

namespace {
bool validate(const std::vector<std::uint8_t>& h, std::size_t bytes) {
    auto word = [&](unsigned offset) {
        Word value;
        std::memcpy(&value, h.data() + offset, sizeof(value));
        return value;
    };
    if (h.size() < 96 || h.size() > 524288 || h.size() % 8 ||
        word(0) != 0x34333231 || word(4) != 24 || word(64) != h.size() ||
        !bytes || bytes % 16 || bytes > 524288 - h.size() || word(68) != bytes ||
        word(16) || word(20) || (h[90] != 1 && h[90] != 2) || word(80) > 32)
        throw std::runtime_error("invalid archive header or code length");

    // Same self-relative sections as services/shader.hpp, without
    // relocating or limiting headers to the live renderer profile.
    std::vector<bool> occupied(h.size());
    auto section = [&](unsigned at, unsigned size, unsigned alignment) {
        auto rel = word(at);
        if (!size && !rel && !word(at+4)) return 0u;
        if (word(at+4) || rel > h.size()-at || at+rel < 96 ||
            (at+rel) % alignment || size > h.size()-at-rel)
            throw std::runtime_error("invalid archive section");
        for (unsigned i = at+rel; i < at+rel+size; ++i) {
            if (occupied[i]) throw std::runtime_error("overlapping archive sections");
            occupied[i] = true;
        }
        return at+rel;
    };
    auto half = [&](unsigned at) { return h[at] | (unsigned(h[at+1]) << 8); };
    const auto user = section(8, 56, 8);
    section(24, 8u*h[91], 4);
    section(32, 8u*h[92], 4);
    section(40, half(88), 4);
    section(48, 4u*word(80), 4);
    section(56, 4u*half(86), 4);
    for (unsigned i = 0; i < 5; ++i)
        section(user+8*i, 2u*half(user+44+2*i), 2);
    return h[90] == 1;
}

void emit(const fs::path& path, const fs::path& directory) {
    auto header = path;
    header.replace_extension(".header");
    auto output = directory / path.filename();
    output.replace_extension(".spv");
    if (path.extension() != ".bin") throw std::runtime_error("expected .bin");
    const auto bytes = read_file(path.c_str());
    const auto h = read_file(header.c_str());
    const bool pixel = validate(h, bytes.size());
    std::vector<Word> code(bytes.size()/4);
    std::memcpy(code.data(), bytes.data(), bytes.size());

    ShaderBinary binary{pixel ? ShaderStage::Fragment : ShaderStage::Vertex,
                        0x200000, code, 0x100000, std::as_bytes(std::span(h))};
    const unsigned base = pixel ? 0 : 8;
    std::array<Word,32> user{};
    GuestContext ctx{};
    ctx.waveSize = 64;
    ctx.userDataBaseRegister = base;
    ctx.userData = user;
    if (pixel) {
        auto& p = ctx.pixel.emplace();
        p.targetOutputMode[0] = 4;
        p.inputAddr = 2;
        p.hasPerspectiveCenterVgpr = true;
        p.interpolatorCount = h[80];
        for (unsigned j = 0; j < 32; ++j) p.interpolatorSettings[j] = j;
    } else ctx.vertex.emplace();
    std::array links{LinkedProgram{pixel ? ProgramRole::Fragment : ProgramRole::Main,
                                   binary, pixel ? 12u : 140u, base, user}};
    GraphicsCompileContext graphics{base, links, std::nullopt, std::nullopt,
                                    GraphicsDrawParameters{0,3,0,1}, std::nullopt, false};
    auto target = Target();
    target.registrationModules = true;
    auto module = Recompile({binary, ctx, target, {0,0,0,pixel ? 128u : 124u}, graphics, false});
    const auto& words = module.spirv;
    if (words.size() < 5 || words[0] != 0x07230203u || !words[3] || words[4])
        throw std::runtime_error("invalid SPIR-V header");

    auto file = std::fopen(output.c_str(), "wbx");
    if (!file) throw std::runtime_error("cannot create new output");
    const auto written = std::fwrite(words.data(), sizeof(Word), words.size(), file);
    if (std::fclose(file) || written != words.size()) {
        fs::remove(output);
        throw std::runtime_error("incomplete module write");
    }
    std::cout << path << " " << (pixel ? "pixel" : "primitive") << " " << words.size() << " words\n";
}
}

int main(int argc, char** argv) {
    if (argc < 3 || !fs::is_directory(argv[1])) {
        std::cerr << "usage: archive_spirv EXISTING_OUTPUT_DIR SHADER.bin ...\n";
        return 2;
    }
    if (setenv("ANYPS5_NO_SHADER_CACHE", "1", 1)) return 2;
    bool failed = false;
    for (int i = 2; i < argc; ++i) {
        try {
            emit(argv[i], argv[1]);
        } catch (const std::exception& e) {
            std::cerr << argv[i] << " " << e.what() << '\n';
            failed = true;
        }
    }
    return failed ? 1 : 0;
}
