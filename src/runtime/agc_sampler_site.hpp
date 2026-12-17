#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>

namespace ps5::runtime {
inline std::optional<uint64_t> relative_call_target(uint64_t begin, uint64_t end, uint64_t next,
                                                   const std::array<uint8_t, 5>& call) {
    if (next < begin || next >= end || next - begin < call.size() || call[0] != 0xe8) return {};
    const int64_t delta = std::bit_cast<int32_t>(std::array{call[1], call[2], call[3], call[4]});
    if (delta < 0 ? uint64_t(-delta) > next - begin : uint64_t(delta) >= end - next) return {};
    return next + delta;
}

struct PostSamplerEdges {
    uint64_t first, second;
    static constexpr uint64_t first_member = 0xb8, second_member = 0x58;
};

inline std::optional<PostSamplerEdges> verify_post_sampler_edges(std::span<const uint8_t> text, uint64_t base,
                                                                uint64_t resume) {
    if (resume < base || text.size() > UINT64_MAX - base || resume - base >= text.size()) return {};
    const auto following = text.subspan(resume - base);
    constexpr auto first = std::to_array<uint8_t>({
        0x48,0x8b,0x45,0xe0,          // load saved caller object
        0xff,0x90,0xb8,0,0,0,        // call its first member
    });
    constexpr auto second = std::to_array<uint8_t>({
        0x48,0x8b,0x45,0xe0, 0x48,0x8b,0x40,0x58,  // load the second member
        0x48,0x8b,0x4d,0xf8, 0x48,0x8b,0x55,0xf8,  // reload the indexed owner
        0x48,0x63,0x92,0x2c,0x07,0,0,               // load and sign-extend index
        0x48,0x8b,0xbc,0xd1,0x50,0x07,0,0,          // load selected argument
        0xff,0xd0,                                   // call the saved member
    });
    if (following.size() <= first.size() || !std::ranges::equal(following.first(first.size()), first)) return {};
    PostSamplerEdges out{resume + first.size(), 0};
    const auto trailing = following.subspan(first.size());
    if (trailing.size() > second.size() && std::ranges::equal(trailing.first(second.size()), second))
        out.second = out.first + second.size();
    return out;
}

struct IndexedSamplerSite {
    uint64_t resume;
    uint64_t owner_extent;
    std::optional<PostSamplerEdges> next_edges{};
    static constexpr uint64_t index_offset = 0x728, table_offset = 0x708, stride = 8;
    static constexpr uint32_t selector = 0;

    std::optional<uint64_t> source_slot(uint64_t owner, auto read_index) const {
        if (!owner || owner_extent < index_offset + sizeof(uint32_t) || owner > UINT64_MAX - owner_extent)
            return {};
        const uint32_t index = read_index(owner + index_offset);
        // Diagnose only the two complementary slots, even though the x86
        // subtraction itself wraps and then sign extends.
        if (index > 1) return {};
        return owner + table_offset + (1 - index) * stride;
    }
};

inline std::optional<IndexedSamplerSite> verify_indexed_sampler_site(std::span<const uint8_t> text,
        uint64_t base, uint64_t surface_return, uint64_t ordinary_sampler_return, uint64_t owner_extent) {
    if (text.size() > UINT64_MAX - base || surface_return < base || ordinary_sampler_return < base ||
        owner_extent < IndexedSamplerSite::index_offset + sizeof(uint32_t))
        return {};
    const auto start = surface_return - base, ordinary = ordinary_sampler_return - base;
    constexpr auto preparation = std::to_array<uint8_t>({
        0x48,0x8b,0x7d,0xe0,                // mov rdi, [rbp-0x20]
        0x48,0x8b,0x45,0xf8,                // mov rax, [rbp-8]
        0x48,0x8b,0x55,0xf8,                // mov rdx, [rbp-8]
        0xb9,1,0,0,0,                      // mov ecx, 1
        0x2b,0x8a,0x28,0x07,0,0,           // sub ecx, [rdx+0x728]
        0x48,0x63,0xc9,                     // movsxd rcx, ecx
        0x48,0x8b,0x94,0xc8,0x08,0x07,0,0, // mov rdx, [rax+rcx*8+0x708]
        0x31,0xf6,                          // xor esi, esi
        0xb9,1,0,0,0,                      // mov ecx, 1
    });
    if (start > text.size() || text.size() - start < preparation.size() + 5 ||
        !std::ranges::equal(text.subspan(start, preparation.size()), preparation))
        return {};

    const auto resume = start + preparation.size() + 5;
    const auto target = [&](uint64_t next) -> std::optional<uint64_t> {
        if (next < 5 || next >= text.size()) return {};
        std::array<uint8_t, 5> call{};
        std::ranges::copy(text.subspan(next - call.size(), call.size()), call.begin());
        return relative_call_target(0, text.size(), next, call);
    };
    const auto expected = target(ordinary);
    if (!expected || target(resume) != expected) return {};
    return IndexedSamplerSite{base + resume, owner_extent, verify_post_sampler_edges(text, base, base + resume)};
}
}
