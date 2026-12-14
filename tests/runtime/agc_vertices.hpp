#pragma once
#include "runtime/agc_vertices.hpp"

#include <bit>
#include <stdexcept>

inline void test_agc_vertices() {
    using namespace ps5;
    using namespace ps5::gpu;
    constexpr Address scratch = 0x80000, base = services::DirectMemory::base;
    constexpr Address size = 4 * 1024 * 1024, top = base + size;
    constexpr Address tail = top - 3 * 4096 - 512, vertices = top + 65536;
    auto engine = cpu::unicorn();
    engine->map(scratch, 4096, 6);
    services::DirectMemory direct;
    auto map = [&](Address physical, Address bytes) {
        auto& memory = engine->memory();
        direct.allocate(memory, bytes, 65536, 12, scratch);
        engine->write(scratch + 8, std::array<uint8_t, 8>{});
        direct.map_named(memory, scratch + 8, bytes, 0x32, 0, physical, 65536, scratch + 16,
            [&](Address address, auto data) { engine->map(address, data.size(), 6); });
    };
    map(0, size);
    map(size, 65536);
    map(size + 65536, 65536);
    engine->protect_data(base, size, 6);
    const auto descriptors = std::bit_cast<std::array<uint8_t, 32>>(std::array<uint64_t, 4>{
        (32ull << 48) | vertices, 0xf00d00000006ull,
        (32ull << 48) | (vertices + 16), 0xabcd00000006ull
    });
    std::array<uint8_t, 192> records{};
    for (size_t i = 0; i < records.size(); ++i) records[i] = uint8_t(13 * i + 5);
    engine->write(vertices, records);
    engine->write(tail, descriptors);
    SubmissionCapture original{Origin::live, 1, 1, 0x2000};
    original.commands = {base, {0xc0001200, 1, 0xc0012d00, 6, 2}};
    const auto& words = original.commands.words;
    engine->write(base, {reinterpret_cast<const uint8_t*>(words.data()), words.size() * 4});
    original.resources.push_back({top - 4096, std::vector<uint8_t>(8, 0x33)});

    runtime::AgcVertices pending;
    auto remember = [&] {
        pending = {};
        pending.remember(*engine, direct, base, base + 8, tail, vertices, descriptors);
    };
    auto reject = [&](SubmissionCapture input, Address down = tail) {
        auto before = input;
        if (pending.append(*engine, direct, input, down, top) || input != before)
            throw std::runtime_error("published unchecked or partial vertex data");
    };
    reject(original); // A draw packet alone never authorizes a read.
    remember();
    engine->protect_data(vertices, 65536, 6);
    reject(original); // Data was not GPU-readable at draw time.
    remember();
    auto capture = original;
    if (!pending.append(*engine, direct, capture, tail - 64, top))
        throw std::runtime_error("verified vertex ranges missing");
    auto expected = original;
    expected.resources.push_back({tail, {descriptors.begin(), descriptors.end()}});
    expected.resources.push_back({vertices, {records.begin(), records.end()}});
    if (capture != expected || decode_submission(encode_submission(capture)) != expected)
        throw std::runtime_error("wrong vertex resource extents");
    reject(capture);
    reject(original, tail + 4);
    reject(original, base + 16);

    auto changed = original;
    changed.commands.words[3] = 3;
    reject(changed);
    changed = original;
    changed.commands.words[0] = 0xc0031000; // Fake draw in an opaque packet.
    reject(changed);
    changed = original;
    changed.commands.words.insert(changed.commands.words.end(), {0xc0012d00, 6, 2});
    reject(changed);
    changed = original;
    changed.origin = Origin::generated;
    reject(changed);
    changed = original;
    changed.resources.push_back({vertices + 191, {0x99}});
    reject(changed);
    changed = original;
    changed.fragment = {tail + 4, {0}};
    reject(changed);

    engine->write(vertices + 191, std::array<uint8_t, 1>{0});
    reject(original);
    engine->write(vertices, records);
    auto substituted = descriptors;
    substituted[31] ^= 1; // Same addresses and strides, new control word.
    engine->write(tail, substituted);
    reject(original);
    engine->write(tail, descriptors);
    if (capture != expected) throw std::runtime_error("capture borrowed guest bytes");

    pending.remember(*engine, direct, base, base + 8, tail, vertices, descriptors);
    reject(original); // No per-draw versions in PS5S v1.
    pending = {};
    pending.remember(*engine, direct, base, base + 8, tail, top, descriptors);
    reject(original); // Descriptor disagrees with trusted startup allocation.
    pending = {};
    services::DirectMemory foreign;
    pending.remember(*engine, foreign, base, base + 8, tail, vertices, descriptors);
    reject(original);
    pending = {};
    reject(original);
}
