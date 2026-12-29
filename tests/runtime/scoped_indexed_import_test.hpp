#pragma once
#include "scoped_indexed_import.hpp"
#include "scoped_indexed_raster.hpp"
#include "scoped_indexed_raster_queue.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <fstream>
#include <sstream>

IndexedMetalProvider generated_metal_provider(std::filesystem::path,
    std::vector<gpu::IndexedManifestHash>,IndexedRasterQueue);

namespace {
// Generated SPIR-V envelopes exercise structural import. Metal executes
// only the two small generated programs below.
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
               std::string_view fault, bool sample_later = true) {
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
                     << R"(},"specialization":[],"bindings":[)";
                const bool sampled = !vertex && i && sample_later;
                std::ostringstream abi;
                abi << R"({"entry_point":")" << name << R"(_main","buffer_size_table_index":null,"push_constant":null,"resources":[)";
                std::string msl = "#include <metal_stdlib>\nusing namespace metal;\n";
                if (bad=="write" || bad=="atomic") {
                    json << R"({"kind":1,"role":0,"set":0,"binding":65,"count":1,"read_only":false,)"
                         << R"("guest_descriptor":[4096,0,4,0],"buffer_written":[)" << (bad=="write" ? "true" : "false")
                         << R"(],"buffer_atomic":[)" << (bad=="atomic" ? "true" : "false")
                         << R"(],"buffer_extent":[4],"buffer_read_bound":[4]}],"push_constants":[)";
                    abi << R"({"type":"storage_buffer","metal_index":1,"count":1,"needs_byte_size":false,"set":0,"binding":65})";
                } else if (sampled) {
                    auto words = [&](unsigned first, unsigned n) {
                        for (unsigned j=0; j<n; ++j) json << (j ? "," : "") << pass.sh.at(first+j);
                    };
                    json << R"({"kind":4,"role":1,"set":0,"binding":68,"count":1,"read_only":false,)"
                         << R"("image_shape":)" << ((bad=="array" || bad=="shape") ? 2 : 1)
                         << R"(,"image_samplers":[1],"guest_descriptor":[)";
                    words(16,8);
                    json << R"(],"buffer_extent":[],"buffer_read_bound":[]},)"
                         << R"({"kind":6,"role":2,"set":0,"binding":122,"count":1,"read_only":true,"guest_descriptor":[)";
                    words(24,4);
                    json << R"(],"buffer_extent":[],"buffer_read_bound":[]}],"memory_offset_dword":12,"shader_data_dwords":12,)"
                         << R"("shader_data_user_words":[4,5,6,7,8,9,10,11,12,13,14,15],"push_constants":[)";
                    for (unsigned j=0; j<48; ++j)
                        json << (j ? "," : "") << ((pass.sh.at(16+j/4)>>(8*(j%4)))&255);
                    abi << R"({"type":"sampled_image","shape":")"
                        << ((bad=="array" || bad=="abi_shape") ? "2d_array" : "2d")
                        << R"(","sample_scalar":"float","metal_index":0,)"
                        << R"("count":1,"needs_byte_size":false,"set":0,"binding":)" << (bad=="binding" ? 69 : 68)
                        << R"(},{"type":"sampler","metal_index":0,"count":1,"needs_byte_size":false,"set":0,"binding":122})";
                    msl += "fragment float4 fragment_main(texture2d<float> t [[texture(0)]],sampler s [[sampler(0)]])"
                           "{return t.sample(s,float2(0.5f));}";
                } else {
                    json << R"(],"push_constants":[)";
                    msl += vertex ? "struct In {float4 p [[attribute(0)]];}; vertex float4 vertex_main(In v [[stage_in]])"
                                    "{return float4(v.p.xy,0,1);}" :
                                    "fragment float4 fragment_main(){return float4(0,1,0,1);}";
                }
                json << "]";
                abi << "]";
                if (vertex) {
                    json << R"(,"vertex_attributes":[{"location":0,"components":4,"fetch_index":0,)"
                         << R"("format_components":2,"guest_descriptor":[)" << pass.sh.at(0x8c)+0x200
                         << "," << (8<<16) << ",3," << 0x4022c << "]}]";
                    abi << R"(,"inputs":[{"location":0,"scalar":"float","components":4,"width":32}])";
                } else abi << R"(,"outputs":[{"location":0,"scalar":"float","components":4,"width":32}])";
                file(name+".json",json.str()+"}");
                file(name+".metal",msl);
                file(name+".abi.json",abi.str()+"}");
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
