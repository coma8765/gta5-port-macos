#pragma once
#include "gpu/fill_dispatch.hpp"
#include "runtime/agc_buffers.hpp"
#include "runtime/agc_compute.hpp"
#include "runtime/agc_direct.hpp"
#include "runtime/agc_vertices.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <string_view>

// Branch the generated eighteen-draw fixture before the new SH and UC lists.
// Use a separate DCB descriptor so the original fixture can append its own
// nineteenth draw without inheriting the compute cursor.
inline void test_static_fill(ps5::cpu::Engine& engine, const ps5::services::DirectMemory& memory,
                             ps5::runtime::AgcVertices staged, const ps5::gpu::SubmissionCapture& prefix,
                             uint64_t top, uint64_t tail, uint64_t uc, uint64_t vertices,
                             const std::array<uint8_t, 32>& views) {
    using namespace ps5;
    using namespace ps5::gpu;
    constexpr Address dcb = 0x100000, ps = dcb + 512, cs = dcb + 1024;
    constexpr Address pixel = dcb + 2048, program = dcb + 2560, output = 0x123400000000;
    constexpr Word count = 0x6000;
    const auto base = prefix.commands.address, sh = top - 8192;
    engine.map(dcb, 16384, 6);
    engine.protect_data(dcb, 16384, 6);
    auto put = [&](Address address, const auto& value) {
        engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    services::Shader shaders;
    auto install = [&](Address header, Address code, Word type, const auto& list) {
        const Word size = type ? 344 : 304;
        put(header, std::array<Word, 2>{0x34333231, 0x18});
        put(header + 8, Address{88});
        put(header + 32, Address{120});
        put(header + 64, std::array<Word, 2>{size, 240});
        put(header + 90, uint8_t(type));
        put(header + 92, uint8_t(list.size() / 2));
        put(header + 152, list);
        shaders.create_embedded(engine.memory(), dcb + 64, header, code, {size, 240}, type,
            [&](Address a, size_t n) { return engine.gpu_readable(a, n); });
    };
    install(ps, pixel, 1, std::array<Word, 4>{8, 0, 9, 0});
    install(cs, program, 0, std::array<Word, 20>{
        0x20c, 0, 0x20d, 0, 0x204, 0, 0x206, 0, 0x212, 0x402c0041, 0x213, 0x90,
        0x205, 0, 0x207, 64, 0x208, 1, 0x209, 1});
    // Generated GFX1010 program from tests/gpu/fill.s.
    constexpr std::array<Word, 9> code{0xd7460001, 0x04010c08, 0x7e0c0206, 0x7e080204,
        0x7e0e0207, 0x7e0a0205, 0xe01c2000, 0x80000401, 0xbf810000};
    put(program, code);
    put(pixel, 0xbf810000u);
    put(dcb, std::array<Address, 7>{base, top, base + prefix.commands.words.size() * 4, tail});
    std::array<uint8_t, 16> pair{};
    engine.read(ps + 152, pair);
    engine.write(sh, pair);
    runtime::append_agc_packet(engine, dcb, std::array<Word, 5>{
        0xc0036300, Word(sh), Word(sh >> 32), 0x80000000, 2});
    put(uc, std::array<Word, 2>{0x24a, 0});
    const auto list = runtime::append_agc_packet(engine, dcb, std::array<Word, 5>{
        0xc0036400, Word(uc), Word(uc >> 32), 0x80000000, 1});
    const auto draw = runtime::agc_draw_auto(engine, {.rdi=dcb, .rsi=6, .rdx=0x40000000}, list + 20);
    staged.remember_direct(engine, memory, base, draw, tail, vertices, views, uc);
    put(dcb + 256, std::array<Word, 8>{Word(output), Word(output >> 32) | 0x100000, count,
        0x4bfac, 1, 2, 3, 4});
    runtime::agc_sh_upload(engine, {.rsp=dcb + 120, .rdi=dcb, .rsi=0x240, .rdx=dcb + 256, .rcx=8});
    runtime::agc_compute_list(engine, {.rdi=dcb, .rsi=cs + 152, .rdx=10});
    const auto last = runtime::agc_compute_dispatch(engine, {.rdi=dcb, .rsi=count, .rdx=1, .rcx=1, .r8=0x21});
    SubmissionCapture capture{Origin::live, 1, 1, 0x2000};
    capture.commands = {base, std::vector<Word>((last + 20 - base) / 4)};
    engine.read(base, {reinterpret_cast<uint8_t*>(capture.commands.words.data()), last + 20 - base});
    runtime::capture_agc_resources(engine, shaders, capture, tail, top);
    if (!staged.append(engine, memory, capture, tail, top))
        throw std::runtime_error("missing vertices after static dispatch");

    // Neither the register table nor either shader may borrow guest bytes.
    // The overwrite needs no previous contents of its destination.
    const auto bytes = encode_submission(capture);
    put(program, 0u);
    put(pixel, 0u);
    put(sh, uint64_t{0});
    const auto replay = decode_submission(bytes);
    if (replay != capture) throw std::runtime_error("mixed submission changed during PS5S round trip");
    std::vector<Snapshot> snapshots;
    for (const auto& r : replay.resources) snapshots.push_back({r.address, r.bytes});
    for (auto address : {ps, cs, pixel, program, sh, uc, tail, vertices})
        if (std::ranges::find(snapshots, address, &Snapshot::address) == snapshots.end())
            throw std::runtime_error("missing mixed resource");
    if (!std::ranges::equal(resource_range(pixel, 4, snapshots),
                            std::bit_cast<std::array<uint8_t, 4>>(0xbf810000u)))
        throw std::runtime_error("pixel shader bytes lost in mixed capture");
    // The generated vertex fixture has a reset but no flip. Reduce only
    // its body so that every indirect read comes from the decoded PS5S.
    auto body = std::span(replay.commands.words).subspan(2);
    const auto events = CommandReducer{}.reduce_ordered({body, snapshots}, base + 8);
    if (events.size() != 20) throw std::runtime_error("wrong mixed command count");
    for (size_t i = 0; i < 19; ++i)
        if (!std::get<CommandEvent>(events[i]).is_reduced_draw())
            throw std::runtime_error("expected draw before compute");
    const auto& restored = std::get<CommandEvent>(events[18]);
    if (restored.count != 6 || restored.first_vertex() || restored.require(0x2c08) != pixel >> 8)
        throw std::runtime_error("static draw state changed");
    const FillDispatch fill(std::get<CommandEvent>(events.back()));
    if (fill.destination().address != output || fill.threads() != count ||
        fill.payload() != std::array<Word, 4>{1, 2, 3, 4} || fill.code(snapshots) != code)
        throw std::runtime_error("wrong fill after static draw");

    // Keep the header, all graphics resources and the live mapping. A
    // missing CS section must still stop the offline decoder at the entry.
    snapshots.erase(std::ranges::find(snapshots, program, &Snapshot::address));
    try {
        fill.code(snapshots);
    } catch (const Error& error) {
        if (std::string_view(error.reason) == "missing_range" && error.address == program) return;
        throw;
    }
    throw std::runtime_error("decoded fill without its captured shader");
}
