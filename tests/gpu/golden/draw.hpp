#pragma once
#include "golden.hpp"
#include "../../../tools/shader_analysis/pixel_draws.hpp"

namespace golden {
using namespace archive_graphics;

inline Inputs resolve(const MetalStage& stage, std::span<const uint32_t> users,
                      std::span<const ps5::gpu::Snapshot> memory, unsigned vertices = 0) {
    Inputs inputs;
    inputs.scalar = archive_graphics::bind(stage.reads,users,memory);
    for (const auto& b : stage.buffers) {
        auto words = descriptor<4>(b.descriptor,stage.reads,inputs.scalar,users);
        auto view = indexed_view(b,words,memory,stage.reads,inputs.scalar,users,vertices);
        if (vertices && view.stride && view.records < vertices)
            throw std::runtime_error("short vertex binding");
        inputs.indexed.push_back(view);
    }
    for (const auto& sample : stage.samples)
        inputs.images.push_back(resolve_sample(sample,stage.reads,inputs.scalar,users,memory));
    return inputs;
}

inline int run_draw(char** argv, auto sanitize) {
    using namespace ShaderRecompiler;
    const char* phase = "context";
    try {
        auto number = [](const char* value) {
            size_t end;
            const auto result = std::stoull(value,&end);
            if (value[end] || *value == '-') throw std::runtime_error("invalid draw parameter");
            return result;
        };
        const auto wave = number(argv[4]);
        if (wave != 32 && wave != 64) throw std::runtime_error("invalid pixel width");
        pixel_draws::fixture({argv[5],argv[6]},{number(argv[7]),number(argv[8])},number(argv[3]),wave,
            [&](const pixel_draws::Draw& draw, const std::array<size_t,2>& indices) {
            const auto& event = draw.event;
            const auto state = event.require(0x2c8b);
            const unsigned count = ((state >> 1) & 31) | ((state >> 22) & 32);
            if (count > 32 || state >> 28) throw std::runtime_error("invalid vertex bank");
            std::vector<uint32_t> users;
            for (unsigned i = 0; i < count; ++i) users.push_back(event.require(0x2c8c+i));
            auto vertex = draw.code(indices[0]), pixel = draw.code(indices[1]);
            phase = "translation";
            RdnaProgram vp, fp;
            DecodeRdnaProgram(vertex,vp);
            DecodeRdnaProgram(pixel,fp);
            const auto vs = vertex_msl(vp,{.base=draw.entries[0],.users=users,
                                           .memory=draw.memory,.vertex_count=event.count});
            phase = "context";
            const auto request = draw.linked_request(vs.varyings);
            if (request.base != draw.entries[1] || request.wave_size != wave ||
                *request.shader_mask > 15 || *request.target_mask > 15 ||
                request.color_info[0] != 0x28 || request.attachments[0].dims != 0x4001)
                throw std::runtime_error("expected 2x2 RGBA8 draw");
            // The offscreen target is private. It must never alias an input.
            const auto target = uint64_t(request.attachments[0].lo) << 8 |
                                uint64_t(request.attachments[0].hi) << 40;
            for (const auto& r : draw.memory)
                if (r.address < target + 16 && target < r.address + r.data.size())
                    throw std::runtime_error("aliased draw target");
            phase = "translation";
            const auto ps = pixel_msl(fp,request);
            phase = "binding";
            if (vs.user_words || !ps.write_mask || ps.write_mask > 15 ||
                ps.formats == 7 || ps.formats == 8)
                throw std::runtime_error("unsupported draw interface");
            Pair pair{vs,resolve(vs,users,draw.memory,event.count),
                         resolve(ps,request.users,draw.memory)};
            pair.pixel_inputs.prefix = pixel_user_prefix(ps,event.require(0x2c0b),request.users,draw.word);
            if (std::string_view(argv[1]) == "--no-metal") {
                std::cout << "verified\n";
                return;
            }
            phase = "metal";
            std::string result;
#ifdef CHECK_METAL
            result = golden::draw(ps,{ps.formats,ps.write_mask,ps.flat_inputs},true,&pair);
#endif
            std::cout << (result.empty() ? "unavailable" : result) << '\n';
        });
        return 0;
    } catch (const ps5::gpu::Error& error) {
        std::cerr << phase << ": " << error.reason << '\n';
    } catch (const std::exception& error) {
        std::cerr << phase << ": " << sanitize(error.what()) << '\n';
    }
    return 2;
}
}
