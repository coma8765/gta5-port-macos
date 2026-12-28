#pragma once
#include "scoped_indexed_import.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <fstream>
#include <sstream>

bool check_indexed_functions(const ps5::gpu::IndexedPair&);

namespace {
// Generated SPIR-V envelopes exercise structural import. Only the generated
// Metal functions are compiled, and no shader is dispatched here.
struct GeneratedPairs {
    std::filesystem::path root;
    std::vector<gpu::IndexedManifestHash> pins;
    GeneratedPairs() {
        auto path = (std::filesystem::temp_directory_path() / "indexed-pairs-XXXXXX").string();
        check(mkdtemp(path.data()) != nullptr);
        root = path;
    }
    ~GeneratedPairs() { std::filesystem::remove_all(root); }

    static auto hash(const auto& bytes) {
        gpu::IndexedManifestHash result;
        CC_SHA256(bytes.data(),bytes.size(),result.data());
        return result;
    }
    static std::string hex(const auto& bytes) {
        std::string value;
        constexpr char digits[] = "0123456789abcdef";
        for (auto b : hash(bytes)) {
            value += digits[b>>4];
            value += digits[b&15];
        }
        return value;
    }

    void write(const gpu::SubmissionCapture& capture, const std::vector<IndexedPassBindings>& passes,
               std::string_view fault) {
        pins.clear();
        const auto identity = hex(gpu::encode_submission(capture));
        for (size_t i = 0; i < passes.size(); ++i) {
            const auto& pass = passes[i];
            const auto dir = root / ("pair"+std::to_string(i));
            std::filesystem::create_directory(dir);
            std::string manifest = "{";
            auto file = [&](const std::string& name, const std::string& bytes) {
                std::ofstream out(dir/name,std::ios::binary);
                check(bool(out << bytes));
                if (manifest.size()>1) manifest += ",";
                manifest += "\""+name+"\":\""+hex(bytes)+"\"";
            };
            for (bool vertex : {true,false}) {
                const std::string name = vertex ? "vertex" : "fragment";
                const auto bad = i && !vertex ? fault : std::string_view{};
                const uint32_t words[]{0x07230203,0x10000,0,2,0,0x3000e,0,1,
                    0x5000f,vertex ? 0u : 4u,1,0x6e69616d,0};
                const std::string module(reinterpret_cast<const char*>(words),sizeof(words));
                file(name+".spv",module);
                const auto entry = indexed_detail::program(capture,pass.sh,vertex,pass.draw).entry;
                std::ostringstream json;
                json << R"({"version":2,"stage":")" << (bad=="stage" ? "vertex" : name)
                     << R"(","entry_point":"main","capture_sha256":")" << (bad=="stale" ? hex(module) : identity)
                     << R"(","spirv_sha256":")" << hex(module) << R"(","spirv_words":13,"guest_entry":)"
                     << entry+(bad=="program" ? 256 : 0)
                     << R"(,"runtime_abi_version":14,"bda_abi_version":0,"push_constant_offset_bytes":0)"
                     << R"(,"color_exports":{"target_mask":15,"shader_mask":15,"export_formats":)"
                     << (bad=="color" ? 2 : 4) << "}"
                     << R"(,"draw":{"queue":1,"sequence":1,"segment_address":)" << capture.commands.address+(bad=="segment")
                     << R"(,"ordinal":)" << (bad=="ordinal" ? 0 : i)
                     << R"(,"packet_word_offset":)" << pass.draw+(bad=="offset")
                     << R"(,"index_address":)" << pass.index.address << R"(,"first_index":)" << pass.index.first
                     << R"(,"index_count":3,"index_width":2,"instance_count":1,"base_vertex":0,"minimum_vertex":0,"maximum_vertex":)"
                     << (bad=="bounds" ? 3 : 2)
                     << R"(},"bindings":[{"kind":1,"role":0,"set":0,"binding":0,"count":1,"read_only":true,)"
                     << R"("guest_descriptor":[4096,0,4,0],"buffer_written":[false],"buffer_atomic":[false],)"
                     << R"("buffer_extent":[4],"buffer_read_bound":[4]}],"specialization":[],"push_constants":[]})";
                file(name+".json",json.str());
                file(name+".metal",std::string("#include <metal_stdlib>\nusing namespace metal;\n")+
                    (vertex ? "vertex float4 vertex_main(device const float4* p [[buffer(0)]]) {return p[0];}" :
                              "fragment float4 fragment_main(device const float4* p [[buffer(0)]]) {return p[0];}"));
                file(name+".abi.json",R"({"entry_point":")"+name+
                    R"(_main","buffer_size_table_index":null,"push_constant":null,"resources":[)"
                    R"({"type":"storage_buffer","metal_index":0,"count":1,"needs_byte_size":false,"set":0,"binding":)"
                    +(bad=="binding" ? "1" : "0")+"}]}");
            }
            manifest += "}";
            check(bool(std::ofstream(dir/"manifest.json") << manifest));
            pins.push_back(hash(manifest));
        }
        if (fault=="swap" || fault=="directories") std::swap(pins[0],pins[1]);
        if (fault=="directories") {
            std::filesystem::rename(root/"pair0",root/"tmp");
            std::filesystem::rename(root/"pair1",root/"pair0");
            std::filesystem::rename(root/"tmp",root/"pair1");
        }
        if (fault=="source") std::ofstream(root/"pair1/fragment.metal") << "changed";
    }
};
}
