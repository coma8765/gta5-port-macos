#pragma once
#include "runtime/agc_event.hpp"
#include "runtime/agc_builder.hpp"
#include "sync.hpp"
#include <string_view>

// Exercise a foreign event at a real packet boundary. The matching event
// must still be accepted after the failed attempt, at the original cursor.
inline void test_sync_event_owner(uint64_t expected, uint64_t foreign, bool target = false) {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t dcb = 0x20000, buffer = 0x30000, bias = 0x800000;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(buffer, 16384, 6);
    engine->protect_data(buffer, 16384, 6);
    std::array<uint64_t, 7> state{buffer, buffer + 128, buffer, 0, 0, 0, 1};
    const auto initial = std::bit_cast<std::array<uint8_t, sizeof(state)>>(state);
    engine->write(dcb, initial);
    std::array<uint8_t, 16> sentinel{};
    sentinel.fill(0xa5);
    engine->write(buffer, sentinel);
    live_profile::SyncSites sites(bias, dcb, [](auto, auto address, auto) { return address; });
    std::vector<PlatformCall> calls;
    const auto sample = stream_sequence(StreamStep::sample);
    const auto acquire = stream_sequence(StreamStep::acquire);
    if (!sample.surface || sample.next != StreamStep::surface || !acquire.surface ||
        acquire.next != StreamStep::inactive || stream_sequence(StreamStep::viewport))
        throw std::runtime_error("wrong stream sync progression");
    sites.append(calls, 0x100000 - 0x608, 0x100000 - 0x550, 0x1a2f0, 0x1a371, true, 0x2616ed);
    PixelSyncOrder stream;
    for (const auto& call : calls) {
        if (stream.accepts_profile(call, 0x1a371, true) || !stream.accepts_profile(call, sample.profile, sample.surface))
            throw std::runtime_error("crossed nested sampler sequence");
        stream.returned(call);
    }
    calls.clear();
    sites.append(calls, 0x100000 - 0x588, 0x100000 - 0x4f0, 0x1c945, 0x26170e, true);
    for (const auto& call : calls) {
        if (stream.accepts_profile(call, 0x35fa, true) || !stream.accepts_profile(call, acquire.profile, true))
            throw std::runtime_error("shared event frame accepted a sampler instead of a surface");
        stream.returned(call);
    }
    calls.clear();
    sites.append_sampler(calls, 0x100000);
    sites.append_surfaces(calls, 0x100000, NestedSurface{0x100000 - 0x5c8, bias + 0x261d85});
    PixelSyncOrder order;
    auto emit = [&](uint64_t caller) {
        for (const auto& call : calls) {
            if (call.sync_profile != (target ? 0x2621f6 : caller) || call.source != 16) continue;
            if (target ? !order.accepts_target(call, bias + expected, bias + caller)
                       : !order.accepts_profile(call, expected, true)) return false;
            agc_event_write(*engine, {.rdi = dcb, .rsi = call.source});
            order.returned(call);
            return true;
        }
        throw std::runtime_error("missing generated event site");
    };
    if (emit(foreign)) throw std::runtime_error("foreign event accepted");
    auto descriptor = initial;
    auto bytes = sentinel;
    engine->read(dcb, descriptor);
    engine->read(buffer, bytes);
    if (descriptor != initial || bytes != sentinel || !emit(expected))
        throw std::runtime_error("rejected event changed the command buffer or phase");
    engine->read(dcb, descriptor);
    engine->read(buffer, bytes);
    state[2] += 8;
    if (std::bit_cast<decltype(state)>(descriptor) != state || bytes == sentinel)
        throw std::runtime_error("matching event did not publish exactly one packet");
}

inline void test_agc_event() {
    test_sync_event_owner(0x35fa, 0x1a371);
    test_sync_event_owner(0x1a371, 0x35fa);
    test_sync_event_owner(0x262a47, 0x262a7f, true);
    test_sync_event_owner(0x262a7f, 0x262a47, true);
    using namespace ps5;
    constexpr uint64_t desc = 0x20000, buffer = 0x100030000ull, page = 16384;
    auto engine = cpu::unicorn();
    engine->map(desc, page, 6);
    engine->map(buffer, page, 6);
    std::array<uint32_t, 8> words{};
    words.fill(0xa5a5a5a5);
    // One preceding word and one reserved dword bracket the three packets.
    std::array<uint64_t, 7> state{buffer, buffer + sizeof(words), buffer + 4, 0, 0, 0, 1};
    engine->write(desc, std::bit_cast<std::array<uint8_t, sizeof(state)>>(state));
    engine->write(buffer, std::bit_cast<std::array<uint8_t, sizeof(words)>>(words));
    auto verify = [&] {
        std::array<uint8_t, sizeof(words)> packets{};
        std::array<uint8_t, sizeof(state)> descriptor{};
        engine->read(buffer, packets);
        engine->read(desc, descriptor);
        if (packets != std::bit_cast<decltype(packets)>(words) ||
            descriptor != std::bit_cast<decltype(descriptor)>(state))
            throw std::runtime_error("wrong AGC event packet or cursor");
    };
    auto reject = [&](uint64_t event, uint64_t address, std::string_view reason) {
        try {
            runtime::agc_event_write(*engine, {.rdi = desc, .rsi = event, .rdx = address});
        } catch (const std::runtime_error& error) {
            if (error.what() != reason) throw;
            verify();
            return;
        }
        throw std::runtime_error("invalid AGC event accepted");
    };
    reject(16, 0, "invalid_agc_packet_range");
    engine->protect_data(buffer, page, 6);
    reject(16, buffer, "unsupported_agc_event_write");
    reject(0x38, 0, "unsupported_agc_event_write");
    reject(45, 0, "unsupported_agc_event_write");
    reject(0x110, 0, "unsupported_agc_event_write");
    auto emit = [&](uint64_t event, uint32_t payload) {
        if (runtime::agc_event_write(*engine, {.rdi = desc, .rsi = event}) != state[2])
            throw std::runtime_error("wrong AGC event packet address");
        const auto index = (state[2] - buffer) / 4;
        words[index] = 0xc0004600;
        words[index + 1] = payload;
        state[2] += 8;
        verify();
    };
    emit(16, 0x410);
    emit(46, 0x2e);
    emit(44, 0x2c);
    reject(44, 0, "unsupported_agc_command_capacity");
}
