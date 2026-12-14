#include "gpu/buffer_view.hpp"
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

namespace {
void reject(auto run, std::string_view reason, std::size_t word) {
    try {
        run();
    } catch (const Error& e) {
        if (reason == e.reason && word == e.offset && e.stage && std::string_view("resource") == e.stage)
            return;
        throw std::runtime_error("incorrect buffer fault");
    }
    throw std::runtime_error("invalid buffer accepted");
}
}

int main() {
    // Cross the 32-bit address boundary. Only the first two records are used,
    // but the entire view, including the final record's padding, must exist.
    constexpr Address base = 0xbeeffffffff0;
    std::array<uint8_t, 64> bytes{};
    bytes[8] = 0x11;
    bytes[24] = 0x22;
    bytes[55] = 0x33;
    Snapshot memory[]{{base + 64, bytes}, {base, bytes}};
    Word descriptor[]{0xfffffff8, 0x0010beef, 3, 0x01014fac};
    auto run = [&]{ return resolve_buffer(descriptor, memory, 2); };
    const auto view = run();
    if (view.address != base + 8 || view.stride != 16 || view.records != 3 ||
        view.bytes.size() != 48 || view.bytes.data() != bytes.data() + 8 ||
        view.bytes.front() != 0x11 || view.bytes[view.stride] != 0x22 || view.bytes.back() != 0x33)
        throw std::runtime_error("incorrect indexed buffer subrange");

    reject([&]{ resolve_buffer(std::span(descriptor).first(3), memory, 1); },
           "invalid_buffer_descriptor", 3);
    reject([&]{ resolve_buffer(descriptor, memory, 0); }, "buffer_bounds", 2);
    reject([&]{ resolve_buffer(descriptor, memory, 4); }, "buffer_bounds", 2);
    for (Word bit = 1; bit; bit <<= 1) {
        descriptor[3] ^= bit;
        reject(run, "unsupported_buffer_control", 3);
        descriptor[3] ^= bit;
    }
    for (Word invalid : {0x4010beefu, 0x8010beefu, 0x0000beefu, 0x0006beefu}) {
        descriptor[1] = invalid;
        reject(run, "unsupported_buffer_stride", 1);
    }
    descriptor[1] = 0x0010beef;
    descriptor[0] += 2;
    reject(run, "unaligned_buffer", 0);
    descriptor[0] -= 2;
    descriptor[2] = 0x10000003; // 4 GiB + 48 must not wrap to 48.
    reject(run, "missing_range", 0);
    descriptor[2] = 3;
    memory[1].data = std::span(bytes).first(55);
    reject(run, "missing_range", 0);
    // Review #124. Two adjacent snapshots cover every byte but provide
    // no evidence of a single allocation spanning the boundary.
    memory[0] = {base + 55, std::span(bytes).subspan(55)};
    reject(run, "missing_range", 0);
    memory[1].data = bytes;
    memory[0].address = base + 55;
    reject(run, "overlapping_snapshot", 0);
    memory[0].address = UINT64_MAX;
    reject(run, "range_overflow", 0);

    constexpr Address last = 0xfffffffffffc;
    Snapshot tail[]{{last, std::span(bytes).first(4)}};
    Word end[]{0xfffffffc, 0x0004ffff, 1, 0x01014fac};
    if (resolve_buffer(end, tail, 1).bytes.size() != 4)
        throw std::runtime_error("last aligned dword missing");
    end[2] = 2;
    reject([&]{ resolve_buffer(end, tail, 1); }, "buffer_overflow", 0);
}
