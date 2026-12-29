#pragma once

#include "observed_fixture.hpp"
#include "gpu/primitive_views.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>

// Generated inputs only. The reducer, PS5S codec and pack importer are real.
// The stage bodies and linked bytes model completed work, never GPU execution.
namespace shader_fixture {
using namespace ps5::gpu;
namespace fs = std::filesystem;

constexpr Address vertex = 0x300020000, fragment = 0x300040000, vertices = 0x2000000;
constexpr Word table = 0x11000, selectors = 0x12000;

inline auto& resource(auto& input, Address at) {
    auto it = std::ranges::find(input.resources, at, &Resource::address);
    if (it == input.resources.end()) throw std::runtime_error("missing fixture resource");
    return *it;
}

inline SubmissionCapture capture(Word count = 6, Word table_address = table, Word shader_mask = 15) {
    auto input = observed_fixture(false, 15, shader_mask);
    input.origin = Origin::live;
    // Keep the first draw, but point it at the 36-record stream for range tests.
    resource(input, table).address = table_address;
    auto& words = input.commands.words;
    words.erase(std::ranges::find(words, 0xc0012d00u), words.end());
    words.insert(words.end(), {0xc0017600, 0x8b, 12 << 1, 0xc0017600, 0xb, 20 << 1,
                               0xc0017600, 0x94, table_address, 0xc0012d00, count, 2});
    return input;
}

inline std::vector<Snapshot> snapshots(const SubmissionCapture& input) {
    std::vector<Snapshot> result;
    for (const auto& r : input.resources) result.push_back({r.address, r.bytes});
    return result;
}

inline CommandEvent draw(const SubmissionCapture& input) {
    const auto memory = snapshots(input);
    const auto frame = CommandReducer{}.reduce_frame({input.commands.words, memory}, input.commands.address,
                                                      FramePolicy::generic);
    return std::get<CommandEvent>(frame.events.back());
}

inline std::string hash(std::string_view bytes) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest);
    std::string text;
    for (auto b : digest) text += std::format("{:02x}", b);
    return text;
}

// Same canonical JSON as tools/anyps5/metal_pack.py json_bytes.
inline constexpr std::string_view version1 = "{\n  \"version\": \"1\"\n}\n";
inline constexpr std::string_view version2 = "{\n  \"version\": \"2\"\n}\n";
inline const auto toolchain = hash(version1), other_toolchain = hash(version2);

inline std::string_view binary(const auto& buffer) {
    return {reinterpret_cast<const char*>(buffer.data()), buffer.size() * sizeof(buffer[0])};
}

inline std::string save(const fs::path& file, std::string_view bytes) {
    std::ofstream out(file, std::ios::binary);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.write(bytes.data(), bytes.size());
    out.close();
    return hash(bytes);
}

inline std::string attributes(const SubmissionCapture& input, const CommandEvent& packet) {
    std::array<Word, 8> words{};
    const auto memory = snapshots(input);
    const auto address = PrimitiveViews(packet, memory, FramePolicy::generic).vertex_descriptor_address();
    std::memcpy(words.data(), resource_range(address, sizeof words, memory).data(), sizeof words);
    auto attr = [&](Word i) {
        const auto* d = words.data() + 4 * i;
        return std::format(R"({{"location":{},"components":4,"fetch_index":0,"format_components":4,
                               "guest_descriptor":[{},{},{},{}]}})", i, d[0], d[1], d[2], d[3]);
    };
    return "[" + attr(0) + "," + attr(1) + "]";
}

inline std::string bindings(const CommandEvent& packet, bool vs) {
    const auto descriptor = [&](Word first, Word count) {
        std::string words;
        for (Word i = 0; i < count; ++i) {
            if (i) words += ',';
            words += std::to_string(packet.require(first + i));
        }
        return words;
    };
    return vs ? std::format(R"([{{
        "set":0,"binding":0,"kind":1,"role":0,"count":2,"read_only":true,
        "guest_descriptor":[{},0,{},0],"buffer_extent":[8,8],"buffer_read_bound":[8,8],
        "buffer_written":[false,false],"buffer_atomic":[false,false]}}])",
        descriptor(0x2c8c, 3), descriptor(0x2c90, 3)) : std::format(R"([{{
        "set":0,"binding":68,"kind":4,"role":1,"count":1,"read_only":true,
        "guest_descriptor":[{}],"buffer_extent":[],"buffer_read_bound":[],
        "image_shape":1,"image_samplers":[1]}},{{
        "set":0,"binding":122,"kind":6,"role":2,"count":1,"read_only":true,
        "guest_descriptor":[{}],"buffer_extent":[],"buffer_read_bound":[]}}])",
        descriptor(0x2c0c, 8), descriptor(0x2c14, 4));
}

inline std::string_view remap(bool vs) {
    return vs ? R"({"entry_point":"vertex_main","resources":[
        {"set":0,"binding":0,"count":2,"metal_index":1,"metal_namespace":"buffer",
         "type":"storage_buffer","needs_byte_size":true,"element_indices":[1,2]}],
        "push_constant":{"metal_index":0,"declared_bytes":128,"required_payload_bytes":4},
        "buffer_size_table":{"metal_index":25,"minimum_bytes":12,"uint_indices":[1,2]}})"
        : R"({"entry_point":"fragment_main","resources":[
        {"set":0,"binding":68,"count":1,"metal_index":0,"metal_namespace":"texture",
         "type":"sampled_image","sample_scalar":"float","shape":"2d","element_indices":[0]},
        {"set":0,"binding":122,"count":1,"metal_index":0,"metal_namespace":"sampler",
         "type":"sampler","element_indices":[0]}],"push_constant":null,"buffer_size_table":null})";
}

struct Compiler {
    std::map<std::string, std::vector<Word>> stages;
    std::map<std::string, std::string> pairs;

    std::string write_pack(const SubmissionCapture& input, const fs::path& dir,
                           const std::string& compiler = toolchain) {
        if (compiler != toolchain && compiler != other_toolchain) throw std::runtime_error("unknown fixture toolchain");
        const auto out = dir / "export", pack = dir / "pack";
        fs::create_directories(out);
        fs::create_directories(pack);
        const auto packet = draw(input);
        const auto capture_hash = save(dir / "frame.ps5s", binary(encode_submission(input)));
        const auto queue = std::format(R"("queue":{},"sequence":{})", input.queue_id, input.sequence);
        const auto range = std::format(R"("packet_word_offset":{},"first_vertex":{},"vertex_count":{})",
                                       packet.offset, packet.first_vertex(), packet.count);
        std::string exported, translated, modules, requests;
        for (const auto entry : {vertex, fragment}) {
            const bool vs = entry == vertex;
            const std::string name = vs ? "vertex" : "fragment";
            const auto layout = vs ? attributes(input, packet) : "[]";
            const auto resources = bindings(packet, vs);
            const auto request = hash(name + compiler + hash(binary(resource(input, entry).bytes)) + layout + resources +
                                      (vs ? "" : std::to_string(packet.require(0xa08f))));
            requests += request;
            auto [stage, compile] = stages.try_emplace(request);
            if (compile) {
                // SPIR-V framing from ordered_frame.py. Carry the synthetic
                // request digest in an OpSourceExtension string.
                auto& code = stage->second;
                code = {0x07230203, 0x00010300, 0, 5, 0, 0x00020011, 1, 0x0003000e, 0, 1,
                        0x0005000f, vs ? 0u : 4u, 1, 0x6e69616d, 0, 0x00120004};
                code.resize(code.size() + 17);
                std::memcpy(code.data() + code.size() - 17, request.data(), request.size());
            }
            const auto module = save(out / (name + ".spv"), binary(stage->second));
            modules += module;
            const auto reflection = save(out / (name + ".json"), std::format(R"({{
                "version":2,"stage":"{}","entry_point":"main","guest_entry":{},
                "capture_sha256":"{}","spirv_sha256":"{}","spirv_words":{},"draw":{{{},{}}},
                "runtime_abi_version":14,"bda_abi_version":0,"push_constant_offset_bytes":0,
                "push_constants":[0,0,0,0],"bindings":{},"vertex_attributes":{},"specialization":[]}})",
                name, entry, capture_hash, module, stage->second.size(), queue, range, resources, layout));
            const auto identity = std::format(
                R"(,"{}":{{"guest_entry":{},"module_sha256":"{}","request_sha256":"{}")",
                name, entry, module, request);
            exported += identity + std::format(R"(,"module":"{}.spv","reflection":"{}.json"}})", name, name);
            translated += identity + std::format(R"(,"reflection_path":"{}.json","reflection_sha256":"{}","binding_remap":{}}})",
                                                 name, reflection, remap(vs));
        }
        auto [pair, link] = pairs.try_emplace(modules);
        if (link) pair->second = hash(modules);
        const auto artifact = save(pack / "pair.metallib", pair->second);
        const auto row = std::format(R"("ordinal":1,"pair_id":"{}",{})", hash(capture_hash + requests), range);
        const auto common = std::format(
            R"("version":1,"capture_sha256":"{}",{},"origin":{},"submit_pc":{},"draw_count":1)",
            capture_hash, queue, Word(input.origin), input.submit_pc);
        const auto frame = save(out / "frame.json", std::format(R"({{{},
            "compiler_revision":"7251c7a862859da6026950850db2287ae027ba14","spirv_target":"vulkan1.1",
            "draws":[{{{},"metal_translation_manifest":"pair.json",
                      "status":"available","missing_or_unsupported_inputs":[]{}}}]}})",
            common, row, exported));
        const auto source = std::format(R"({},"source_frame_sha256":"{}","toolchain_sha256":"{}")",
                                        common, frame, compiler);
        const auto result = row + R"(,"status":"translated")" + translated;
        const auto manifest = save(pack / "pair.json", std::format(
            R"({{{},{},"artifact_path":"pair.metallib","artifact_sha256":"{}"}})", source, result, artifact));
        return save(pack / "pack.json", std::format(R"({{{},"toolchain":{},"draws":[{{{},
            "metal_translation_manifest":"pair.json","metal_translation_manifest_sha256":"{}"}}]}})",
            source, compiler == toolchain ? version1 : version2, result, manifest));
    }
};

inline std::string write_pack(const SubmissionCapture& input, const fs::path& dir,
                              const std::string& compiler = toolchain) {
    return Compiler{}.write_pack(input, dir, compiler);
}
}
