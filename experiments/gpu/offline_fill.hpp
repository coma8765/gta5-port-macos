#pragma once
#include "gpu/buffer_view.hpp"
#include "gpu/shader/fragment_resource.hpp"

#include <cstring>

namespace ps5::gpu {
namespace offline_fill_detail {
// GFX10.3, one scalar load and one indexed R32_UINT or R8_UINT array
// store. Track definitions through the actual register allocation. Only
// complete straight-line programs with a proven store and end are accepted.
inline void decode(std::span<const Word> code, bool image) try {
    enum Source { unknown, local_x, local_y, global_x, global_y, layer, scalar };
    std::array<Source, 4> v{local_x, image ? local_y : unknown};
    Word loaded{};
    bool ready{};
    size_t cursor{};
    auto read = [&](size_t pc) {
        if (cursor == code.size()) throw Error{"truncated_scalar_fill", pc};
        return code[cursor++];
    };
    while (cursor < code.size()) {
        const auto pc = cursor;
        const auto op = read(pc);
        if ((op & ~3u) == 0xd7460000) { // V_LSHL_ADD_U32
            const auto args = read(pc);
            const Word axis = (args >> 18) & 255;
            const Word group = image ? 12 + axis : 8;
            const Word shift = image ? 3 : 6;
            if (axis > (image ? 1u : 0u) ||
                args != (group | ((128 + shift) << 9) | ((256 + axis) << 18)) ||
                v[axis] != (axis ? local_y : local_x))
                throw Error{"invalid_scalar_fill_position", pc};
            v[op & 3] = axis ? global_y : global_x;
        } else if ((op & ~(127u << 6)) == (image ? 0xf4200004 : 0xf4200002)) {
            // S_BUFFER_LOAD_DWORD, null offset. Ordinary SGPRs after the
            // grid inputs and VCC_LO may hold this value.
            const Word dst = (op >> 6) & 127;
            if (loaded || dst < (image ? 15u : 9u) || (dst > 101 && dst != 106) ||
                read(pc) != 0xfa000000)
                throw Error{"invalid_scalar_fill_load", pc};
            loaded = dst;
        } else if (op == 0xbf8cc07f && loaded && !ready) { // S_WAITCNT lgkmcnt(0)
            ready = true;
        } else if ((op & 0xfe01fe00) == 0x7e000200) { // V_MOV_B32
            const Word dst = (op >> 17) & 255, src = op & 511;
            if (dst >= v.size()) throw Error{"invalid_scalar_fill_vgpr", pc};
            if (image && src == 14) v[dst] = layer;
            else if (ready && src == loaded) v[dst] = scalar;
            else throw Error{"invalid_scalar_fill_move", pc};
        } else if (op == (image ? 0xf0200128 : 0xe0102000)) {
            // IMAGE_STORE dmask:x 2D_ARRAY or BUFFER_STORE_FORMAT_X IDXEN.
            const auto args = read(pc);
            const auto coord = args & 255, data = (args >> 8) & 255;
            if ((args >> 16) != (image ? 0u : 0x8000u) || data >= v.size() ||
                v[data] != scalar || coord >= v.size() || v[coord] != global_x ||
                (image && (coord > 1 || v[coord + 1] != global_y || v[coord + 2] != layer)))
                throw Error{"invalid_scalar_fill_store", pc};
            const auto end = cursor;
            if (read(end) != 0xbf810000) throw Error{"missing_scalar_fill_end", end};
            return; // Registered allocations can contain post-program metadata.
        } else throw Error{"unsupported_scalar_fill_instruction", pc};
    }
    throw Error{"missing_scalar_fill_store", cursor};
} catch (Error& e) {
    e.at_word("compute", code);
    throw;
}

inline void program(const SubmissionCapture& capture, const CommandEvent& cmd,
                    std::span<const Snapshot> memory, bool image, Address target, size_t size) {
    using namespace fragment_resource;
    const Binding binding{cmd.require(0x2e0c), cmd.require(0x2e0d), cmd.offset};
    if (binding.hi > 255 || !binding.entry()) throw Error{"invalid_compute_entry", cmd.offset};
    std::optional<Allocation> code;
    auto check_alias = [&](Address start, size_t bytes) {
        if (start < target + size && target < start + bytes)
            throw Error{"compute_alias", cmd.offset, target, size, "resource"};
    };
    for (const auto& resource : capture.resources) {
        if (auto allocation = match(resource, binding, Stage::compute, true, true)) {
            if (code) throw Error{"ambiguous_fill_header", cmd.offset};
            check_alias(resource.address, resource.bytes.size());
            code = allocation;
        }
    }
    if (!code) throw Error{"missing_fill_header", cmd.offset};
    check_alias(code->address, code->size);
    const auto bytes = resource_range(code->address, code->size, memory);
    const auto start = binding.entry() - code->address;
    if (start >= bytes.size() || std::ranges::none_of(memory, [&](const Snapshot& range) {
            return range.address == code->address && range.data.size() == code->size;
        })) throw Error{"invalid_fill_code", cmd.offset, code->address, code->size, "resource"};
    std::vector<Word> words((bytes.size() - start) / 4);
    std::memcpy(words.data(), bytes.data() + start, words.size() * 4);
    try { decode(words, image); }
    catch (Error& e) {
        e.word_address = binding.entry() + e.offset * 4;
        throw;
    }
}

// Both spans borrow bytes from the original, unmodified capture.
struct Inputs {
    bool image;
    Address target;
    std::span<const uint8_t> input, backing;
};

inline Inputs preflight(const SubmissionCapture& capture, const CommandEvent& cmd) {
    const std::span<const Word> words = capture.commands.words;
    const std::array<Word, 5> dispatch{0xc0031500, cmd.count, 1, 1, 0x41};
    if (cmd.kind != CommandKind::dispatch || !cmd.count || cmd.thread_dimensions ||
        cmd.offset > words.size() || words.size() - cmd.offset < dispatch.size() ||
        !std::ranges::equal(dispatch, words.subspan(cmd.offset, dispatch.size())))
        throw Error{"invalid_fill_grid", cmd.offset};
    const bool image = cmd.require(0x2e12) == 0x402c0080;
    if ((!image && cmd.require(0x2e12) != 0x402c0040) ||
        cmd.require(0x2e13) != (image ? 0xb98u : 0x90u) ||
        cmd.require(0x2e07) != (image ? 8u : 64u) ||
        cmd.require(0x2e08) != (image ? 8u : 1u) || cmd.require(0x2e09) != 1)
        throw Error{"unsupported_scalar_fill_layout", cmd.offset};
    for (Word reg = 0x2e04; reg <= 0x2e06; ++reg)
        if (cmd.get(reg).value_or(0)) throw Error{"invalid_fill_grid", cmd.offset};

    const auto low = cmd.require(0x2e40), high = cmd.require(0x2e41);
    Address target;
    size_t size;
    if (image) {
        // AnyPS5 7251c7a8 TextureFormat.cpp format 5 and TextureTiling.cpp
        // GetBlockLayout: one aligned SW_64KB_Z_X tile, one array slice.
        target = (Address(low) << 8) | (Address(high & 255) << 40);
        size = 65536;
        if (!target || target % size || cmd.count != 1 || (high & ~255u) != (5u << 20) ||
            cmd.require(0x2e42) || cmd.require(0x2e43) != 0xd1800204 ||
            cmd.require(0x2e44) || cmd.require(0x2e45) != 0x700000 ||
            cmd.require(0x2e46) || cmd.require(0x2e47))
            throw Error{"unsupported_scalar_fill_image", cmd.offset, target, size, "resource"};
    } else {
        target = low | (Address(high & 65535) << 32);
        size = size_t(cmd.count) * 64 * 4;
        if (!target || target % 4 || size > (128u << 20) || (high >> 16) != 4 ||
            cmd.require(0x2e42) != size / 4 || cmd.require(0x2e43) != 0x14204)
            throw Error{"unsupported_scalar_fill_buffer", cmd.offset, target, size, "resource"};
    }
    const Word reg = image ? 0x2e48 : 0x2e44;
    const Word upper = cmd.require(reg + 1);
    const Address src = cmd.require(reg) | (Address(upper & 65535) << 32);
    if (!src || src % 4 || (upper >> 16) != 16 || cmd.require(reg + 2) != 1 ||
        cmd.require(reg + 3) != 0x4dfac)
        throw Error{"unsupported_scalar_fill_constant", cmd.offset, src, 4, "resource"};
    check_resource_range(target, size);
    if ((src < target + size && target < src + 4) ||
        (capture.commands.address < target + size && target < capture.commands.address + words.size_bytes()))
        throw Error{"compute_alias", cmd.offset, target, size, "resource"};

    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    program(capture, cmd, memory, image, target, size);
    const auto input = resource_range(src, 4, memory);
    const auto backing = resource_range(target, size, memory);
    // Avoid assuming a narrowing behavior outside the R8_UINT range.
    if (image && (input[1] || input[2] || input[3])) throw Error{"scalar_fill_conversion", cmd.offset};
    return {image, target, input, backing};
}
}

// Static diagnostics only. No output allocation, stores or queue effects.
inline void inspect_fill(const SubmissionCapture& capture, const CommandEvent& cmd) {
    (void)offline_fill_detail::preflight(capture, cmd);
}

// Execute only a validated scalar fill. Return a private write after readback verification.
Resource offline_fill_metal(const SubmissionCapture&, const CommandEvent&);

// CPU reference for an isolated dispatch reduced from this capture. Return
// the new allocation without publishing it or completing a guest queue.
inline Resource offline_fill(const SubmissionCapture& capture, const CommandEvent& cmd) {
    const auto [image, target, input, backing] = offline_fill_detail::preflight(capture, cmd);
    Resource result{target, {backing.begin(), backing.end()}};
    if (image) {
        // Only (0,0,0) is in bounds; its tile offset is zero.
        result.bytes[0] = input[0];
    } else {
        for (size_t i = 0; i < backing.size(); i += 4) std::memcpy(result.bytes.data()+i, input.data(), 4);
    }
    return result;
}
}
