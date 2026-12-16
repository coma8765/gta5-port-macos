#pragma once
#include "runtime/agc_compute_guard.hpp"
#include "runtime/agc_event.hpp"
#include "runtime/agc_static_sample_copy.hpp"

inline void test_static_dispatch() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t dcb = 0x20000, base = 0x100030000ull, size = 4 * 1024 * 1024;
    constexpr uint64_t top = base + size, tail = top - 0x8600;
    constexpr uint64_t upload = base + 256, list = upload + 40, packet = list + 88, end = packet + 20;
    constexpr uint64_t surface = top + 16384 - 17 * 16;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, size + 16384, 6);
    engine->protect_data(base, size + 16384, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(upload, std::array<uint32_t, 10>{0xc0087600, 0x240, uint32_t(surface),
        uint32_t(surface >> 32) | (16u << 16), 17, 0xabcd, 0, 1, 2, 3});
    put(list, std::array<uint32_t, 22>{
        0xc0027600, 0x20c, 11, 12, 0xc0017600, 0x212, 13, 0xc0017600, 0x212, 14,
        0xc0027600, 0x216, 15, 16, 0xc0017600, 0x21b, 17, 0xc0037600, 0x220, 18, 19, 20});
    put(packet, DispatchRestart::Packet{0xc0031500, 17, 1, 1, 0x61});
    {
        // The restored stream uses the same compute sequence below a new allocation.
        constexpr uint64_t stream_tail = top - 0x8b00;
        StreamDispatch stream{};
        auto retained = [&] { return stream.retained(*engine, base); };
        auto publish = [&](uint64_t at, uint64_t up) {
            put(dcb, std::array<uint64_t, 4>{base, top, up, stream_tail});
            return stream.pin(*engine, dcb, base, at, stream_tail, 17);
        };
        put(dcb, std::array<uint64_t, 4>{base, top, list, tail});
        if (stream.pin(*engine, dcb, base, upload, tail, 17) || retained())
            throw std::runtime_error("static allocation accepted for stream dispatch");
        if (!publish(upload, list) || retained() || !publish(list, packet) || retained() ||
            !publish(packet, end) || !retained() || publish(packet, end))
            throw std::runtime_error("wrong stream dispatch publication");
        put(dcb + 16, end + 16);
        for (auto at : {upload + 36, list + 84, packet + 4}) {
            std::array<uint8_t, 1> byte{};
            engine->read(at, byte);
            put(at, uint8_t(byte[0] ^ 1));
            if (retained()) throw std::runtime_error("changed stream dispatch retained");
            engine->write(at, byte);
            if (!retained()) throw std::runtime_error("restored stream dispatch rejected");
        }
    }
    SurfaceSyncCursor cursor;
    StaticDispatch saved{};
    auto matches = [&](uint64_t at) { return saved.matches(*engine, dcb, base, at, tail, cursor); };
    auto pin = [&](uint64_t at, uint32_t records = 17) {
        return saved.pin(*engine, dcb, base, at, tail, records);
    };
    put(dcb, std::array<uint64_t, 4>{base, top, list, tail});
    if (matches(list) || pin(upload, 0) || pin(upload, 18) || pin(list) || pin(UINT64_MAX - 8))
        throw std::runtime_error("unpublished static dispatch accepted");
    put(dcb + 24, tail + 512);
    if (saved.pin(*engine, dcb, base, upload, tail + 512, 17))
        throw std::runtime_error("wrong static dispatch allocation");
    put(dcb + 24, tail);
    put(upload + 8, uint32_t(surface + 16));
    if (pin(upload)) throw std::runtime_error("truncated static surface accepted");
    put(upload + 8, uint32_t(surface));
    if (!pin(upload) || saved.packet != upload || !matches(list) || matches(packet))
        throw std::runtime_error("wrong static upload cursor");
    put(upload + 36, 4u);
    if (matches(list)) throw std::runtime_error("changed upload before shader list");
    put(dcb + 16, packet);
    if (pin(list)) throw std::runtime_error("changed upload during shader list");
    put(upload + 36, 3u);
    if (pin(list, 16) || !pin(list) || saved.packet != list || !matches(packet))
        throw std::runtime_error("wrong static shader cursor");
    put(list + 84, 21u);
    if (matches(packet)) throw std::runtime_error("changed shader before dispatch");
    put(dcb + 16, end);
    if (pin(packet)) throw std::runtime_error("changed shader during dispatch");
    put(list + 84, 20u);
    put(packet + 4, 16u);
    if (pin(packet)) throw std::runtime_error("changed dispatch count accepted");
    put(packet + 4, 17u);
    if (!pin(packet) || saved.packet != packet || !matches(end) || pin(packet) ||
        matches(end - 4) || saved.matches(*engine, dcb, base, end, tail + 512, cursor))
        throw std::runtime_error("static dispatch identity mismatch");
    for (uint64_t at = upload; at < end; at += 4) {
        std::array<uint8_t, 1> byte{};
        engine->read(at, byte);
        put(at, uint8_t(byte[0] ^ 1));
        if (matches(end)) throw std::runtime_error("modified compute words accepted during sampler");
        engine->write(at, byte);
    }
    put(dcb + 24, tail + 512);
    if (matches(end)) throw std::runtime_error("stale static dispatch tail");
    put(dcb + 24, tail);
    for (auto event : {16u, 46u}) {
        if (!matches(end)) throw std::runtime_error("verified sampler event rejected");
        agc_event_write(*engine, {.rdi = dcb, .rsi = event});
        if (matches(end)) throw std::runtime_error("untracked sampler cursor advance");
        cursor.event_written();
    }
    put(dcb + 16, end + 8);
    if (matches(end)) throw std::runtime_error("replayed sampler event accepted");
    cursor.scratch_copied();
    constexpr auto copied = end + 16 + sizeof(scratch_words);
    put(dcb + 16, copied);
    if (!matches(end)) throw std::runtime_error("sampler scratch copy rejected");
    cursor.acquired(true);
    put(dcb + 16, copied + 32);
    if (!matches(end)) throw std::runtime_error("sampler range acquire rejected");
    put(packet + 4, 16u);
    if (matches(end)) throw std::runtime_error("changed dispatch count at global acquire");
    put(packet + 4, 17u);
    put(upload + 16, 16u);
    if (matches(end)) throw std::runtime_error("changed record count at global acquire");
    put(upload + 16, 17u);
    if (!matches(end)) throw std::runtime_error("restored dispatch rejected");
    using Next = StaticDispatch::Next;
    auto advance = [&](uint64_t up) { return saved.acquired(*engine, up, 7, 2) == Next::sampler; };
    constexpr auto second = copied + 64;
    StaticSampleCopy copy;
    const std::array<uint32_t, 2> header{0xc0147600, 12};
    put(base, header);
    put(base + 8, 42u);
    if (!copy.pin(*engine, base, base, base + 88 + 20 + 56))
        throw std::runtime_error("missing static pixel source");
    auto clone = [&](uint64_t destination) {
        copy.destination = destination;
        put(destination, header);
        put(destination + 8, copy.data);
        if (!copy.copied(*engine)) throw std::runtime_error("static pixel copy rejected");
    };
    clone(second);
    auto short_run = saved;
    if (short_run.acquired(*engine, second, 2, 0) != Next::writer ||
        !short_run.resume_after_copy(*engine, second + 88, copy) ||
        short_run.acquired(*engine, second + 88 + StaticDispatch::sampler_bytes, 2, 0) != Next::complete)
        throw std::runtime_error("short sampler profile failed");
    cursor.acquired(false);
    put(dcb + 16, second);
    if (advance(second - 4) || advance(second + 4) ||
        !advance(second) || !matches(second) || advance(second))
        throw std::runtime_error("incorrect second sampler transition");
    put(dcb + 16, end);
    if (matches(end) || matches(second)) throw std::runtime_error("rewound first sampler");
    put(dcb + 16, second);
    put(packet + 4, 16u);
    if (matches(second)) throw std::runtime_error("changed dispatch at second sampler");
    put(packet + 4, 17u);
    constexpr auto third = second + 16 + sizeof(scratch_words) + 64;
    if (advance(third - 4) || advance(third + 4) ||
        !advance(third) || matches(third))
        throw std::runtime_error("incorrect third sampler transition");
    put(dcb + 16, third);
    if (!matches(third) || advance(third + (third - second) - 4))
        throw std::runtime_error("incorrect final sampler count");
    put(upload + 16, 18u);
    if (matches(third)) throw std::runtime_error("changed upload at third sampler");
    put(upload + 16, 17u);
    constexpr auto reserve = third + 16 + sizeof(scratch_words) + 64;
    constexpr auto payload = reserve + 22 * sizeof(uint32_t);
    auto writer = [&](uint64_t up, uint64_t at = 0) {
        return saved.writer_matches(*engine, dcb, base, up, tail, at);
    };
    if (writer(third) || writer(reserve)) throw std::runtime_error("early static writer");
    if (saved.acquired(*engine, reserve, 7, 2) != Next::writer || saved.acquired(*engine, reserve, 7, 2) != Next::invalid)
        throw std::runtime_error("missing or repeated writer");
    put(dcb + 16, reserve);
    if (!writer(reserve) || writer(reserve, reserve) || writer(payload, reserve))
        throw std::runtime_error("incorrect reservation boundary");
    if (saved.writer_matches(*engine, dcb + 8, base, reserve, tail, 0) ||
        saved.writer_matches(*engine, dcb, base, reserve, tail - 512, 0))
        throw std::runtime_error("substituted writer buffer");
    put(dcb + 16, reserve - 4);
    if (writer(reserve - 4)) throw std::runtime_error("rewound acquire accepted");
    for (auto words : {12u, 16u, 20u, 28u}) {
        const auto up = reserve + (words + 2) * sizeof(uint32_t);
        put(dcb + 16, up);
        if (writer(up, reserve) != (words == 20))
            throw std::runtime_error("wrong static writer extent");
    }
    put(dcb + 16, payload);
    if (writer(payload, reserve + 4) || writer(payload, reserve - 4) || writer(payload))
        throw std::runtime_error("substituted static writer packet");
    put(dcb + 24, tail + 512);
    if (writer(payload, reserve)) throw std::runtime_error("stale static writer tail");
    put(dcb + 24, tail);
    for (auto at : {upload, list, packet}) {
        std::array<uint8_t, 1> byte{};
        engine->read(at, byte);
        put(at, uint8_t(byte[0] ^ 1));
        if (writer(payload, reserve)) throw std::runtime_error("stale compute packet at lookup");
        engine->write(at, byte);
    }
    if (!writer(payload, reserve)) throw std::runtime_error("restored static writer rejected");
    clone(reserve);
    auto resume = [&](uint64_t at) { return saved.resume_after_copy(*engine, at, copy); };
    if (resume(payload - 4) || resume(payload + 4) || !resume(payload) || resume(payload) || !matches(payload))
        throw std::runtime_error("wrong sampler continuation after payload");
    put(reserve + 8, 99u);
    if (!matches(payload)) throw std::runtime_error("edited clone invalidated source");
    for (auto at : {base, base + 4, base + 8, base + 87}) {
        std::array<uint8_t, 1> byte{};
        engine->read(at, byte);
        put(at, uint8_t(byte[0] ^ 1));
        if (matches(payload) || advance(payload + StaticDispatch::sampler_bytes) || saved.sampler != 3)
            throw std::runtime_error("changed draw source accepted before fourth sampler");
        engine->write(at, byte);
        if (!matches(payload)) throw std::runtime_error("restored draw source rejected");
    }
    uint64_t up = payload;
    for (unsigned i = 3; i < 7; ++i) {
        up += StaticDispatch::sampler_bytes;
        if (saved.sampler != i || saved.acquired(*engine, up - 4, 7, 2) != Next::invalid ||
            saved.acquired(*engine, up + 4, 7, 2) != Next::invalid ||
            saved.acquired(*engine, up, 7, 2) != (i == 6 ? Next::complete : Next::sampler) ||
            saved.acquired(*engine, up, 7, 2) != Next::invalid)
            throw std::runtime_error("sampler advanced without a complete acquire");
        put(dcb + 16, up);
        if (!matches(up)) throw std::runtime_error("lost post-copy sampler cursor");
    }
    if (!saved.retained(*engine, base) || saved.acquired(*engine, up + StaticDispatch::sampler_bytes, 7, 2) != Next::invalid)
        throw std::runtime_error("incorrect dispatch lifetime");
    put(base + 8, 43u);
    if (saved.retained(*engine, base)) throw std::runtime_error("changed draw source at restart");
    put(base + 8, 42u);
    if (!saved.retained(*engine, base)) throw std::runtime_error("restored draw source at restart rejected");
    put(packet + 4, 16u);
    if (saved.retained(*engine, base)) throw std::runtime_error("changed dispatch after sampler completion");
}

inline void test_agc_compute_guard() {
    test_static_dispatch();
    using namespace ps5;
    constexpr uint64_t dcb = 0x10000, page = 16384, base = 0x400000, size = 4 * 1024 * 1024;
    constexpr uint64_t top = base + size, up = base + 256;
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->map(base, size, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    std::array<uint64_t, 4> state{base, top, up, top - 3 * 4096};
    put(dcb, state);
    auto buffer = [&](uint64_t cursor) { return runtime::valid_command_buffer(*engine, dcb, base, cursor); };
    engine->protect_data(base, size - page, 6);
    if (buffer(0)) throw std::runtime_error("partially GPU-visible DCB accepted");
    engine->protect_data(top - page, page, 6);
    if (!buffer(0) || !buffer(up) || buffer(up + 4))
        throw std::runtime_error("compute cursor mismatch");
    for (auto [index, value] : std::array<std::array<uint64_t, 2>, 6>{{
             {0, base + 4}, {1, top - 4}, {2, base - 4}, {2, up + 1},
             {3, up}, {3, top - 2 * 4096}}}) {
        auto bad = state;
        bad[index] = value;
        put(dcb, bad);
        if (buffer(0)) throw std::runtime_error("invalid live compute buffer accepted");
    }

    state[2] = state[3];
    put(dcb, state);
    if (buffer(state[2]) || !runtime::valid_command_buffer(*engine, dcb, base, state[2], true) ||
        runtime::valid_command_buffer(*engine, dcb, base, state[2] - 4, true))
        throw std::runtime_error("wrong full queue payload check");

    // Put the modifier exactly at the mapping end to catch over-wide reads.
    constexpr uint64_t header = dcb + page - 304, special = header + 284;
    auto valid = [&](uint64_t modifier) { return runtime::valid_compute_modifier(*engine, header, modifier); };
    put(header + 40, special);
    put(header + 64, 304u);
    put(header + 88, uint16_t{20});
    put(special + 16, 0x21u);
    if (!valid(0x21) || valid(0x100000021ull)) throw std::runtime_error("wrong compute modifier");
    for (uint16_t length : std::array<uint16_t, 3>{0, 19, 21}) {
        put(header + 88, length);
        if (valid(0x21)) throw std::runtime_error("invalid special extent accepted");
    }
    put(header + 88, uint16_t{20});
    put(special + 16, 0x20u);
    if (valid(0x21)) throw std::runtime_error("changed compute modifier accepted");
    put(header + 40, header + 72);
    put(header + 88, 0x21u);
    if (valid(0x21)) throw std::runtime_error("special section inside fixed header");
}
