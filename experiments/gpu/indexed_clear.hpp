#pragma once
#include "gpu/shader/indexed_program.hpp"
#include "gpu/tiled.hpp"
#include "../live/scoped_image_store.hpp"
#include "../live/scoped_texel.hpp"

namespace ps5::gpu {
inline BufferRange indexed_clear_extent(std::span<const Word,8> d) {
    if (d[3] != 0xd1b00f2e) {
        const auto image = runtime::live_profile::scoped_detail::linear_float_store(d[3])
                         ? linear_data_image(d) : linear_bgra_image(d);
        return {image.address, image.bytes};
    }
    // Single-slice BGRA8 array, SW_64KB_R_X. A uniform store covers
    // the native allocation only when there are no inactive edge texels.
    if ((d[1] & ~0xc00000ffu) != (56u << 20) || (d[2] & ~0x0fffcfffu) ||
        d[4] || (d[5] & ~0x00700000u) || d[6] || d[7])
        throw Error{"unsupported_indexed_clear_image", 0};
    const auto tiles = rgba_tiles((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),
                                  1 + (d[1] >> 30) + ((d[2] & 4095) << 2), 1 + (d[2] >> 14));
    if (tiles.size != std::size_t(tiles.row_bytes()) * tiles.height || tiles.size > max_submission_bytes)
        throw Error{"invalid_indexed_clear_extent", 0};
    return {tiles.address, tiles.size};
}

// Resolve from the same immutable program snapshots used by the compiler
// and the current ordered data snapshots. Return a staged write only.
inline Resource indexed_clear(const SubmissionCapture& capture, const GridStep& grid,
                              std::span<const Snapshot> memory) try {
    namespace live = ps5::runtime::live_profile;
    const auto& commands = capture.commands.words;
    const auto at = grid.offset;
    if (at > commands.size() || commands.size() - at < 5 || commands[at] != 0xc0031500 ||
        grid.control != 0x41 || commands[at+4] != grid.control || commands[at+1] != grid.x ||
        commands[at+2] != grid.y || commands[at+3] != grid.z)
        throw Error{"invalid_indexed_clear_grid", at};
    auto sh = [&](Word reg) {
        const auto value = register_value(grid.registers, 0x2c00 + reg);
        if (!value) throw Error{"missing_indexed_clear_register", at, 0x2c00 + reg};
        return *value;
    };
    // Fresh queue group origins default to zero, as in scoped_indexed_compute.
    for (Word reg = 0x2e04; reg <= 0x2e06; ++reg)
        if (register_value(grid.registers, reg).value_or(0))
            throw Error{"invalid_indexed_clear_origin", at};
    if (sh(0x207) != 8 || sh(0x208) != 8 || sh(0x209) != 1 ||
        sh(0x212) != 0x402c0081 || sh(0x213) != (0xb80 | (12u << 1)))
        throw Error{"unsupported_indexed_clear_layout", at};
    const auto program = bind_indexed_program(capture.resources, grid);
    auto verify = [&](Address base, std::span<const uint8_t> bytes) {
        if (!std::ranges::equal(bytes, resource_range(base, bytes.size(), memory)))
            throw Error{"changed_indexed_clear_program", at, base, bytes.size()};
    };
    verify(program.header_address, program.header);
    verify(program.code_address, program.code);
    std::array<Word,15> code;
    if (program.instructions().size() < sizeof(code))
        throw Error{"unsupported_indexed_clear_kernel", at};
    std::memcpy(code.data(), program.instructions().data(), sizeof(code));
    std::array<Word,12> user;
    for (Word i = 0; i < user.size(); ++i) user[i] = sh(0x240 + i);
    const auto input = live::scoped_image_store_input(code, user);
    if (!input) throw Error{"unsupported_indexed_clear_kernel", at};
    const auto image = indexed_clear_extent(std::span(user).first<8>());
    auto disjoint = [&](Address addr, std::size_t n) {
        if (n && addr < image.address + image.bytes && image.address < addr + n)
            throw Error{"indexed_clear_alias", at, addr, n};
    };
    for (const auto* buf : {&capture.commands, &capture.vertex, &capture.fragment})
        disjoint(buf->address, buf->words.size() * sizeof(Word));
    disjoint(program.header_address, program.header.size());
    disjoint(program.code_address, program.code.size());
    disjoint(input->address, input->bytes);
    resource_range(image.address, image.bytes, memory);
    const auto constants = resource_range(input->address, input->bytes, memory);
    std::array<Word,4> raw;
    if (constants.size() != sizeof(raw)) throw Error{"invalid_indexed_clear_input", at};
    std::memcpy(raw.data(), constants.data(), sizeof(raw));
    auto [address, bytes] = live::encode_dense_image(std::span(user).first<8>(), raw, grid.x, grid.y, grid.z);
    if (address != image.address || bytes.size() != image.bytes)
        throw Error{"invalid_indexed_clear_extent", at};
    return {address, std::move(bytes)};
} catch (Error& e) {
    e.offset = grid.offset;
    throw;
} catch (const std::runtime_error&) {
    throw Error{"invalid_indexed_clear_extent", grid.offset};
}
}
