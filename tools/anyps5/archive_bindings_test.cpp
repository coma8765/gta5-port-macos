#include "archive_bindings.hpp"
#include <array>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace archive_graphics;
using namespace ps5::gpu;

static void require(bool ok) {
    if (!ok) throw std::runtime_error("unexpected scalar binding");
}

int main() try {
    constexpr Address base = 0x1200001000;
    constexpr std::array<Word, 8> users{0x1000, 0x100012, 8, 0x4dfac,
                                       0x1040, 0x100012, 4, 0x4dfac};
    std::array<uint8_t, 132> data{};
    std::array memory{Snapshot{base-4, data}};
    require(archive_graphics::bind({}, {}, {}).empty());
    const Read reads[]{{4, 0, 64}, {0, 12, 16}, {0, 4, 4}, {0, 8, 8}, {4, 0, 32}};
    const auto bound = archive_graphics::bind(reads, users, memory);
    require(bound.size() == 2);
    require(bound[0].slot == 0 && bound[0].data.data() == data.data()+4 && bound[0].data.size() == 28);
    require(bound[1].slot == 4 && bound[1].data.data() == data.data()+68 && bound[1].data.size() == 64);
    auto rejects = [](Read read, std::span<const Word> u, std::span<const Snapshot> m, std::string_view why) {
        try {
            (void)archive_graphics::bind({&read, 1}, u, m);
        } catch (const Error& e) {
            require(e.reason == why);
            return;
        }
        throw std::runtime_error("accepted invalid binding");
    };
    rejects({UINT32_MAX-1,0,4}, users, memory, "invalid_scalar_descriptor_slot");
    rejects({1,0,4}, users, memory, "invalid_scalar_descriptor_slot");
    rejects({4,0,4}, std::span(users).first(7), memory, "invalid_scalar_descriptor_slot");
    rejects({0,0,12}, users, memory, "invalid_scalar_load_width");
    rejects({0,3,4}, users, memory, "unaligned_buffer");
    rejects({0,UINT32_MAX-3,4}, users, memory, "buffer_bounds");
    rejects({4,60,8}, users, memory, "buffer_bounds");
    auto bad = users;
    bad[3] ^= 1;
    rejects({0,0,4}, bad, memory, "unsupported_buffer_control");
    bad = users;
    bad[1] |= 0x80000000;
    rejects({0,0,4}, bad, memory, "unsupported_buffer_stride");
    bad[0] = 0xfffffffc;
    bad[1] = 0x10ffff;
    rejects({0,0,4}, bad, memory, "buffer_overflow");
    std::array partial{Snapshot{base+4, std::span(data).first(4)}};
    rejects({0,4,4}, users, partial, "missing_range");
    std::array overlap{partial[0], memory[0]};
    rejects({0,4,4}, users, overlap, "overlapping_snapshot");
    return 0;
} catch (const Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
