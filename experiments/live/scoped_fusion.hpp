#pragma once

#include "services/fused_header.hpp"
#include "services/hull_fusion.hpp"
#include "services/scoped_shader.hpp"

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8, libSceAgc/Misc/src/ShaderFusion.cpp. The guest receives
// a shallow shader and its scratch SH array. Only an internal, contiguous
// GS allocation is registered for later GPU resource resolution.
inline uint64_t fuse_scoped_shader(cpu::Engine& engine, services::ScopedShader& shaders,
                                   const cpu::Registers& r, auto&& owned) {
    using namespace services;
    using fused_header_detail::get;
    using Image = std::vector<uint8_t>;
    constexpr uint64_t invalid = 0x8a6c0008u, limit = 1ull << 48;
    auto& memory = engine.memory();
    auto read = [&](uint64_t at, size_t size) {
        Image bytes(size);
        if (!at || at > limit-size || memory.read(at,bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_fusion_input");
        return bytes;
    };
    if (!r.rdi || r.rdi%8 || r.rdi > limit-96 || !r.rsi || !r.rdx)
        throw std::runtime_error("invalid_fusion_arguments");
    const auto a = read(r.rsi,96)[90], b = read(r.rdx,96)[90];
    const bool gs = a == 4 && b == 6;
    if (!gs && !(a == 5 && b == 7)) return invalid;

    struct Half { Image image, code; uint32_t stages; };
    auto half = [&](uint64_t header, uint8_t type) {
        Half result{};
        shaders.for_each_shader([&](const Shader::Record& entry, size_t n, auto snapshot) {
            if (entry.header != header) return;
            if (entry.type != type || snapshot.size() < 96 || snapshot.size() > 65536 ||
                !n || n > (4u<<20) || n%4 || !owned(header,snapshot.size(),false) ||
                !owned(entry.code,n,true) || !engine.gpu_readable(entry.code,n))
                throw std::runtime_error("unowned_fusion_input");
            result.image = read(header,snapshot.size());
            if (!std::ranges::equal(result.image,snapshot) || get<uint64_t>(snapshot,16) != entry.code ||
                get<uint32_t>(snapshot,68) != n)
                throw std::runtime_error("stale_shader_half");
            const auto special = get<uint64_t>(snapshot,40) - header;
            if (special > snapshot.size()-16 || get<uint16_t>(snapshot,88) < 16)
                throw std::runtime_error("invalid_fusion_specials");
            result.stages = get<uint32_t>(snapshot,special+12);
            if (gs) result.code = read(entry.code,n);
        });
        if (result.image.empty()) throw std::runtime_error("unregistered_shader_half");
        return result;
    };
    const auto front = half(r.rsi,a), back = half(r.rdx,b);
    if ((front.stages ^ back.stages) & (1u << (gs ? 22 : 21))) return invalid;
    const size_t bytes = 8u * back.image[92];
    if (!r.rcx || r.rcx%4 || !bytes || r.rcx > limit-bytes)
        throw std::runtime_error("invalid_fusion_scratch");
    auto overlap = [](uint64_t p, size_t n, uint64_t q, size_t m) {
        return p < q ? q-p < n : p-q < m;
    };
    auto exclude = [&](uint64_t at, size_t n) {
        if (overlap(at,n,r.rdi,96) || overlap(at,n,r.rcx,bytes))
            throw std::runtime_error("fusion_output_alias");
    };
    if (overlap(r.rdi,96,r.rcx,bytes)) throw std::runtime_error("fusion_output_alias");
    uint64_t next = ScopedShader::fusion_base;
    shaders.for_each_shader([&](const Shader::Record& entry, size_t n, auto snapshot) {
        exclude(entry.header,snapshot.size());
        exclude(entry.code,n);
        if (entry.header >= ScopedShader::fusion_base && entry.header < ScopedShader::fusion_limit)
            next = std::max<uint64_t>(next,(entry.header+snapshot.size()+16383)&~uint64_t(16383));
    });
    const auto old_scratch = read(r.rcx,bytes);
    auto publish = [&](Image header, std::span<const uint8_t> sh) {
        if (sh.size() != bytes || header.size() < 96) throw std::runtime_error("invalid_fused_result");
        header.resize(96);
        std::memcpy(header.data()+32,&r.rcx,8);
        if (memory.write(r.rcx,sh) != cpu::CopyResult::ok)
            throw std::runtime_error("fusion_scratch_unwritable");
        try {
            if (memory.write(r.rdi,header) != cpu::CopyResult::ok)
                throw std::runtime_error("fusion_result_unwritable");
        } catch (...) {
            if (memory.write(r.rcx,old_scratch) != cpu::CopyResult::ok)
                throw std::runtime_error("fusion_rollback_failed");
            throw;
        }
    };
    if (!gs) {
        const auto sh = fused_hull_registers(front.image,r.rsi,back.image,r.rdx);
        auto result = back.image;
        result[90] = 3;
        std::fill_n(result.begin()+8,8,0);
        publish(std::move(result),sh);
        return 0;
    }

    const auto code = fuse_geometry_code(front.code,back.code,get<uint32_t>(front.image,72));
    const auto offset = geometry_fusion_back_offset(front.code);
    auto build = [&](uint64_t header, uint64_t address) {
        return fused_geometry_header(front.image,r.rsi,back.image,r.rdx,header,address,code.size(),offset);
    };
    // Recover identical resident programs through the serialized registry.
    // The candidate's complete header and code must still agree byte-for-byte.
    Image reused;
    shaders.for_each_shader([&](const Shader::Record& entry, size_t n, auto snapshot) {
        if (!reused.empty() || entry.type != 2 || entry.code < ScopedShader::fusion_base ||
            entry.code >= ScopedShader::fusion_limit || n != code.size()) return;
        auto candidate = build(entry.header,entry.code);
        if (!std::ranges::equal(candidate,snapshot)) return;
        if (!engine.gpu_readable(entry.code,n) || read(entry.header,snapshot.size()) != candidate)
            throw std::runtime_error("stale_fused_shader");
        if (read(entry.code,n) == code) reused = std::move(candidate);
    });
    auto output = [&](const Image& image) {
        // The builder places SH immediately after the fixed header.
        publish(image,std::span(image).subspan(96,bytes));
    };
    if (!reused.empty()) output(reused);
    else {
        const auto header = next + ((code.size()+7)&~size_t(7));
        auto image = build(header,next);
        shaders.publish_fused(engine,header,next,image,code,[&] { output(image); });
    }
    return 0;
}
}
