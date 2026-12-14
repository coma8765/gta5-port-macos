#pragma once
#include "runtime/agc_vertex_copy.hpp"
#include "services/memory.hpp"

inline void test_vertex_copy() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100108, dcb = 0x110100, vertices = 0x200000;
    constexpr uint64_t base = 0x100000000, size = 4 * 1024 * 1024, top = base + size;
    constexpr uint64_t dst = top - 3 * 4096 - 512, src = dcb - 36;
    auto engine = cpu::unicorn();
    for (auto address : {sp - 0x108, dcb - 256, vertices}) engine->map(address, 16384, 6);
    engine->map(base, size, 6);
    engine->protect_data(base, size, 6);
    PlatformCall site{Service::copy, 0x4020, 0x804000, sp, dst, src, 32, vertices};
    site.callers = PlatformCall::Callers{sp + 40, sp + 72, 0x805000, 0x806000};
    const NestedSurface surface{sp - 0xb0, 0x807000, 0x808000, 0x300000, 0x400000};
    cpu::Registers r{.rsp = sp, .rdi = dst, .rsi = src, .rdx = 32, .rbp = sp + 40};
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    const std::array<std::pair<uint64_t, uint64_t>, 18> fields{{
        {sp + 40, sp + 72}, {sp + 48, site.callers->resume}, {sp + 56, surface.storage},
        {sp + 64, dcb}, {sp + 72, sp + 120}, {sp + 80, site.callers->parent_resume},
        {sp + 96, surface.target}, {sp + 104, surface.storage}, {sp + 120, sp + 232},
        {sp + 128, surface.parent_resume}, {dcb, base}, {dcb + 8, top}, {dcb + 24, dst},
        {src, (32ull << 48) | vertices}, {src + 8, 6}, {src + 16, (32ull << 48) | (vertices + 16)},
        {src + 24, 6}, {sp, site.return_pc}}};
    for (auto [address, value] : fields) put(address, value);
    put(dcb + 16, base + 0x100);
    std::array<uint8_t, 34> sentinel{}, actual{};
    sentinel.fill(0xa5);
    put(dst - 1, sentinel);
    auto valid = [&] { return valid_vertex_copy(*engine, r, site, surface, dcb, base); };
    if (valid()) throw std::runtime_error("CPU-only vertex records accepted");
    engine->protect_data(vertices, 16384, 6);
    if (!valid()) throw std::runtime_error("vertex descriptor copy rejected");
    for (auto [address, value] : fields) {
        put(address, value ^ 1ull);
        if (valid()) throw std::runtime_error("changed vertex copy field accepted");
        put(address, value);
    }
    for (auto field : {&cpu::Registers::rsp, &cpu::Registers::rbp, &cpu::Registers::rsi,
                       &cpu::Registers::rdi, &cpu::Registers::rdx}) {
        ++(r.*field);
        if (valid()) throw std::runtime_error("changed vertex copy argument accepted");
        --(r.*field);
    }
    put(dcb + 16, dst + 4);
    if (valid()) throw std::runtime_error("overlapping command range");
    put(dcb + 16, base + 0x100);
    put(src, (16ull << 48) | vertices);
    if (valid()) throw std::runtime_error("wrong vertex stride");
    put(src, (32ull << 48) | vertices);
    engine->read(dst - 1, actual);
    if (!valid() || actual != sentinel ||
        services::guest_memcpy(engine->memory(), dst, src, 32) != dst)
        throw std::runtime_error("invalid vertex upload");
    engine->read(dst - 1, actual);
    engine->read(src, std::span(sentinel).subspan(1, 32));
    if (actual != sentinel) throw std::runtime_error("wrong vertex descriptor extent");

    constexpr uint64_t frame = sp - 64, layout = dcb + 128, entry = top - 3 * 4096 + 16;
    constexpr uint64_t pair = 0x24a;
    put(layout, pair);
    put(frame + 0x50, pair);
    VertexDescriptors staged{};
    engine->read(dst, staged);
    auto matches = [&](bool copied) {
        return valid_vertex_config(*engine, frame, layout, entry, copied, site, surface, dcb, base, staged);
    };
    if (!matches(false) || matches(true))
        throw std::runtime_error("invalid vertex configuration before copy");
    services::guest_memcpy(engine->memory(), entry, frame + 0x50, 8);
    if (!matches(true)) throw std::runtime_error("vertex configuration not published");
    for (auto address : {frame + 0x50, layout, entry, sp + 56, sp + 64, sp + 72,
                         sp + 80, sp + 96, sp + 104, sp + 120, sp + 128, dcb + 24,
                         src, src + 16, dst, dst + 16}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte.front() ^ 1));
        if (matches(true)) throw std::runtime_error("changed vertex configuration");
        engine->write(address, byte);
    }
    // The draw CALL overwrites the old source with its return PC.
    // Only the already published entry can authorize the draw.
    auto drawing = [&] {
        return valid_vertex_config(*engine, frame, layout, entry, true, site, surface, dcb, base, staged, true);
    };
    put(frame + 0x50, 0x804040ull);
    if (matches(true) || !drawing()) throw std::runtime_error("wrong draw source lifetime");
    put(entry, pair + 1);
    if (drawing()) throw std::runtime_error("draw accepted changed register");
    put(entry, pair);
    put(frame + 0x50, pair);
    auto wrong = staged;
    wrong.back() ^= 1;
    if (valid_vertex_config(*engine, frame, layout, entry, true, site, surface, dcb, base, wrong))
        throw std::runtime_error("different staged vertex descriptor accepted");
    put(src + 8, 5ull);
    put(dst + 8, 5ull);
    if (matches(true)) throw std::runtime_error("substituted both vertex descriptor sets");
    put(src + 8, 6ull);
    put(dst + 8, 6ull);
    put(entry, pair | (1ull << 32));
    put(frame + 0x50, pair | (1ull << 32));
    if (matches(false) || matches(true)) throw std::runtime_error("changed vertex configuration value");
    put(entry, pair);
    put(frame + 0x50, pair);
    if (valid_vertex_config(*engine, frame + 16, layout, entry, true, site, surface, dcb, base, staged) ||
        valid_vertex_config(*engine, frame, layout, dst, false, site, surface, dcb, base, staged) ||
        valid_vertex_config(*engine, frame, layout, top - 8192, false, site, surface, dcb, base, staged))
        throw std::runtime_error("wrong vertex configuration frame or table");
}
