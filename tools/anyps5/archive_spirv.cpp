// Diagnostic compilation of one unrelocated graphics archive record.
// No guest addresses are dereferenced. The context is a generated fixture.
#include "capture_request.hpp"

#include <charconv>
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

void emit(const fs::path& path, const fs::path& directory, bool invocation, bool wave32, bool subgroup64, bool position, bool posZ,
          bool depth, const char* userFile, const std::vector<std::pair<std::string_view,const char*>>& regions) {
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
    if (userFile) {
        const auto bytes = read_file(userFile);
        if (bytes.size() != sizeof(user)) throw std::runtime_error("expected 32 user words");
        std::memcpy(user.data(), bytes.data(), sizeof(user));
    }
    if (depth && !pixel) throw std::runtime_error("depth profile requires fragment stage");
    // Specialize indirect descriptors from caller-owned immutable regions.
    // Addresses are guest values. Never cast one to a host pointer.
    std::vector<std::vector<uint8_t>> backing;
    std::vector<MemoryRegion> memory;
    for (auto [address, file] : regions) {
        if (address.starts_with("0x")) address.remove_prefix(2);
        uint64_t start = 0;
        auto end = address.data()+address.size();
        auto parsed = std::from_chars(address.data(),end,start,16);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            throw std::runtime_error("expected hexadecimal guest address");
        auto& bytes = backing.emplace_back(read_file(file));
        if (bytes.empty() || start > UINT64_MAX-bytes.size())
            throw std::runtime_error("invalid guest region");
        for (const auto& old : memory)
            if (start < old.guestAddress+old.bytes.size() && old.guestAddress < start+bytes.size())
                throw std::runtime_error("overlapping guest regions");
        memory.push_back({start,std::as_bytes(std::span(bytes))});
    }
    GuestContext ctx{};
    ctx.memory = memory;
    // Optional diagnostic override only. A host SIMD width does not establish
    // the original guest wave size. Replay must use the captured stage state.
    ctx.waveSize = wave32 ? 32 : 64;
    ctx.userDataBaseRegister = base;
    ctx.userData = user;
    if (pixel) {
        auto& p = ctx.pixel.emplace();
        p.wave32 = wave32;
        p.depthExportEnable = depth;
        if (!depth) p.targetOutputMode[0] = 4;
        if (invocation) p.targetExportMapping.fill(0xe4); // identity RGBA
        p.inputAddr = posZ ? 0x702 : position ? 0x302 : 2;
        p.posZ = posZ;
        p.posX = p.posY = position;
        p.hasPerspectiveCenterVgpr = true;
        p.interpolatorCount = h[80];
        for (unsigned j = 0; j < 32; ++j) p.interpolatorSettings[j] = j;
    } else ctx.vertex.emplace();
    std::array links{LinkedProgram{pixel ? ProgramRole::Fragment : ProgramRole::Main,
                                   binary, pixel ? 12u : 140u, base, user}};
    GraphicsCompileContext graphics{base, links, std::nullopt, std::nullopt,
                                    GraphicsDrawParameters{0,3,0,1}, std::nullopt, false};
    auto target = Target();
    // A logical wave64 dispatch can preserve both halves of saved EXEC
    // even when the underlying Metal SIMD groups are 32 lanes wide.
    if (subgroup64) target.subgroupSize = 64;
    target.registrationModules = true;
    const unsigned budget = pixel ? 128u : 124u;
    auto module = Recompile({binary, ctx, target, {0,0,0,budget}, graphics, false});
    const auto& words = module.spirv;
    if (words.size() < 5 || words[0] != 0x07230203u || !words[3] || words[4])
        throw std::runtime_error("invalid SPIR-V header");

    // DescriptorBindingBuilder::Populate stores the complete runtime block
    // in ShaderData.guestDescriptor when it cannot reside in push constants.
    const DescriptorBinding* storage = nullptr;
    auto& data = module.pushConstants;
    if (invocation) {
        for (const auto& binding : module.bindings) {
            if (binding.role != DescriptorRole::ShaderData) continue;
            const auto stage = pixel ? RuntimeAbi::Stage::Fragment : RuntimeAbi::Stage::Main;
            if (storage || module.runtimeAbiVersion != RuntimeAbi::Version ||
                binding.descriptorSet != (pixel ? RuntimeAbi::FragmentDescriptorSet : RuntimeAbi::DescriptorSet) ||
                binding.binding != RuntimeAbi::BindingNumber(stage, RuntimeAbi::Binding::ShaderData) ||
                binding.kind != DescriptorKind::StorageBuffer || binding.count != 1 ||
                binding.guestDescriptor.empty() || binding.guestDescriptor.size() != module.shaderDataDwords ||
                !module.pushConstants.empty())
                throw std::runtime_error("inconsistent shader data binding");
            storage = &binding;
        }
        if (module.shaderDataDwords && !storage && data.empty())
            throw std::runtime_error("missing shader data");
        if (!data.empty()) {
            // PushConstantArrayType declares uint[32] in both stages. Only
            // pad the unused ABI tail after verifying the full zero-offset
            // payload. The stage budget limits allocation, not array extent.
            constexpr auto extent = RuntimeAbi::PushConstantDwords * sizeof(Word);
            static_assert(extent == 128);
            if (data.size() != size_t(module.shaderDataDwords)*sizeof(Word) || data.size() > budget)
                throw std::runtime_error("invalid compiler push payload");
            data.resize(extent);
        }
    }
    auto write = [](const fs::path& file, const void* src, size_t length) {
        auto f = std::fopen(file.c_str(), "wbx");
        if (!f) throw std::runtime_error("cannot create " + file.string());
        auto n = length ? std::fwrite(src, 1, length, f) : 0;
        if (std::fclose(f) || n != length) {
            fs::remove(file);
            throw std::runtime_error("incomplete write to " + file.string());
        }
    };
    write(output, words.data(), words.size()*sizeof(Word));
    if (invocation) {
        auto push = output;
        push.replace_extension(".push");
        bool wrotePush = false;
        try {
            write(push, data.data(), data.size());
            wrotePush = true;
            if (storage) {
                auto sidecar = output;
                sidecar.replace_extension(".data");
                const auto& block = storage->guestDescriptor;
                write(sidecar, block.data(), block.size()*sizeof(Word));
                std::cout << "data_bytes=" << block.size()*sizeof(Word)
                          << " data_set=" << storage->descriptorSet
                          << " data_binding=" << storage->binding << " ";
            }
        } catch (...) {
            fs::remove(output);
            if (wrotePush) fs::remove(push);
            throw;
        }
        if (position && pixel) std::cout << (posZ ? "pixel_inputs=0x702 " : "pixel_inputs=0x302 ");
        if (wave32) std::cout << "diagnostic_wave_override=32 ";
        std::cout << "push=" << data.size() << " specialization=" << module.specialization.size()
                  << " bindings=" << module.bindings.size() << " ";
    }
    std::cout << path << " " << (pixel ? "pixel" : "primitive") << " " << words.size() << " words\n";
}
}

int main(int argc, char** argv) {
    const bool invocation = argc > 1 && std::string_view(argv[1]) == "--invocation";
    int directory = invocation ? 2 : 1;
    bool wave32 = false, subgroup64 = false, position = false, posZ = false, depth = false;
    const char* userFile = nullptr;
    std::vector<std::pair<std::string_view,const char*>> regions;
    while (invocation && directory < argc) {
        const std::string_view arg = argv[directory];
        if (arg == "--wave32") wave32 = true;
        else if (arg == "--subgroup64") subgroup64 = true;
        else if (arg == "--position-xy") position = true;
        else if (arg == "--position-xyz") position = posZ = true;
        else if (arg == "--depth") depth = true;
        else if (arg == "--user" && directory+1 < argc) userFile = argv[++directory];
        else if (arg == "--region" && directory+2 < argc) {
            regions.emplace_back(argv[directory+1],argv[directory+2]);
            directory += 2;
        }
        else break;
        ++directory;
    }
    if ((wave32 && subgroup64) || (!regions.empty() && !userFile) || (userFile && argc != directory+2) || argc < directory+2 || !fs::is_directory(argv[directory])) {
        std::cerr << "usage: archive_spirv [--invocation [--wave32|--subgroup64] [--position-xy|--position-xyz] [--depth] [--user FILE [--region HEX FILE]...]] EXISTING_OUTPUT_DIR SHADER.bin ...\n";
        return 2;
    }
    if (setenv("ANYPS5_NO_SHADER_CACHE", "1", 1)) return 2;
    bool failed = false;
    for (int i = directory+1; i < argc; ++i) {
        try {
            emit(argv[i], argv[directory], invocation, wave32, subgroup64, position, posZ, depth, userFile, regions);
        } catch (const std::exception& e) {
            // Recompiler exceptions may append the entire private request.
            const std::string_view message(e.what());
            std::cerr << argv[i] << " " << message.substr(0, message.find_first_of("\r\n")) << '\n';
            failed = true;
        }
    }
    return failed ? 1 : 0;
}
