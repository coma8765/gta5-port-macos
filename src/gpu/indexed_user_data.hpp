#pragma once

#include "gpu/commands.hpp"

namespace ps5::gpu {
// Cap the copied graphics table at one KiB. Compute has separate fixed-size scratch.
inline constexpr Word indexed_pixel_eud_words = 256;
struct IndexedDescriptorLayout {
    Word pointer, words; // User SGPR pair index and extended user-data size in dwords.
    std::vector<Word> buffers, images, samplers; // Dword offsets within extended user data.
    std::vector<Word> direct_buffers{}, direct_images{}, direct_samplers{}; // Stage SGPR indices.
    // Subsets of buffers/direct_buffers declared in the compute RW Sharp table.
    std::vector<Word> rw_buffers{}, direct_rw_buffers{};
    std::vector<Word> direct_rw_images{}, rw_images{};
    bool procedural{}; // Indexed vertex stage without a fetch table or EUD.
    bool direct_fetch{}; // Direct T# and V#s preceding the indexed fetch pointers.
};

using IndexedPixelLayout = IndexedDescriptorLayout;

// AnyPS5 7251c7a8 SceShaders.hpp ShaderUserData/ShaderSharp and
// ShaderConstants.hpp PtrExtendedUserData. The caller supplies the exact
// registered, relocated stage header. Never follow a guest pointer here.
inline std::optional<IndexedDescriptorLayout> indexed_descriptor_layout(
        Address header, std::span<const uint8_t> h, bool compute, bool capture = false,
        bool vertex = false) {
    constexpr Address limit = Address{1} << 48;
    if (!header || header % 8 || h.size() < 96 || h.size() > 65536 ||
        header > limit - h.size() || (vertex && compute) || h[90] != (compute ? 0 : vertex ? 2 : 1)) return {};
    auto read = [&](size_t at, unsigned bytes) {
        Address value = 0;
        for (unsigned i = 0; i < bytes; ++i) value |= Address(h[at+i]) << (8*i);
        return value;
    };
    // The user record, direct offsets and four Sharp tables are disjoint
    // sections. An empty array may be null or point one past the header.
    std::array<std::pair<size_t,size_t>,6> sections{};
    size_t used = 0;
    auto section = [&](size_t field, size_t bytes, size_t alignment) -> std::optional<size_t> {
        const auto address = read(field,8);
        if (!address && !bytes) return 0;
        if (address < header + 96 || address % alignment || address > header + h.size()) return {};
        const auto at = size_t(address - header);
        if (bytes > h.size() - at) return {};
        if (bytes) {
            for (size_t i = 0; i < used; ++i)
                if (at < sections[i].second && sections[i].first < at + bytes) return {};
            sections[used++] = {at,at + bytes};
        }
        return at;
    };
    const auto user = section(8,56,8);
    if (!user || read(*user+42,2) || read(*user+44,2) != 11) return {};
    const Word words = Word(read(*user+40,2));
    const auto direct = section(*user,22,2);
    if (words > (compute ? 128u : indexed_pixel_eud_words) || !direct) return {};
    // DecodeVertexStageInfo has no fixed-function fetch in this case.
    // Do not treat a partially bound direct table as a procedural shader.
    bool procedural = vertex && !words && !read(80,4);
    for (size_t i=0; procedural && i<11; ++i)
        procedural = read(*direct+2*i,2) == 0xffff;
    // Type-2 stage with two input semantics and no EUD. The direct
    // texture and one or two scalar V#s end at the fetch pointer pairs.
    const auto scalar_count = read(*user+52,2);
    const bool direct_fetch = vertex && !words && read(80,4)==2 &&
        read(*user+46,2)==1 && !read(*user+48,2) && !read(*user+50,2) &&
        (scalar_count==1 || scalar_count==2) &&
        read(*direct+16,2)==8+4*scalar_count && read(*direct+20,2)==10+4*scalar_count;
    if (!compute && !words && !capture && !procedural && !direct_fetch) return {};
    if (procedural && (read(*user+46,2)!=1 || read(*user+48,2) ||
                       read(*user+50,2) || read(*user+52,2)!=1)) return {};
    const Word pointer = Word(read(*direct+5*2,2));
    // Direct-only headers declare no EUD and mark its SGPR absent.
    if (words ? (pointer >= 31 || ((compute || vertex) && pointer % 2)) : pointer != 0xffff) return {};
    IndexedDescriptorLayout result{pointer,words,{},{},{}};
    std::array<bool,32+indexed_pixel_eud_words> occupied{};
    if (words) occupied[pointer] = occupied[pointer+1] = true;
    // The primitive shader shares its direct user bank with the fetch
    // tables. Only the three known pointer pairs may appear in this layout.
    if (vertex && !procedural) {
        for (size_t i = 0; i < 11; ++i) {
            if (i == 5) continue;
            const auto slot = read(*direct+2*i,2);
            if (i != 8 && i != 10) {
                if (slot != 0xffff) return {};
                continue;
            }
            if (slot >= 31 || slot % 2 || occupied[slot] || occupied[slot+1]) return {};
            occupied[slot] = occupied[slot+1] = true;
        }
    }
    for (size_t kind = 0; kind < 4; ++kind) {
        const auto count = read(*user+46+kind*2,2);
        const auto table = section(*user+8+kind*8,count*2,2);
        // Capture may follow mixed image/sampler tables. Execution still
        // requires its own proof of each read and write.
        const bool mixed = compute && capture && words;
        if (!table || (count && !mixed && kind == (compute ? 2u : 1u))) return {};
        for (size_t i = 0; i < count; ++i) {
            const Word sharp = Word(read(*table+2*i,2));
            const bool buffer = sharp & 0x8000;
            if (!buffer && (kind == 3 || (compute && !mixed && (kind != 1 || words)))) return {};
            const Word offset = sharp & 0x7fff;
            const Word width = kind == 2 || buffer ? 4 : 8;
            if (offset + width > 32 + words) return {};
            for (Word j = offset; j < offset + width; ++j) {
                if (occupied[j]) return {};
                occupied[j] = true;
            }
            if (offset < 32) {
                if (offset + width > 32 || ((compute || vertex) && offset % 4)) return {};
                if (kind == 1) (buffer ? result.direct_rw_buffers : result.direct_rw_images).push_back(offset);
                if (kind == 2) result.direct_samplers.push_back(offset);
                else (buffer ? result.direct_buffers : result.direct_images).push_back(offset);
                continue;
            }
            const Word relative = offset - 32;
            if (kind == 1) (buffer ? result.rw_buffers : result.rw_images).push_back(relative);
            if (kind == 2) result.samplers.push_back(relative);
            else (buffer ? result.buffers : result.images).push_back(relative);
        }
    }
    if (procedural && (result.direct_images != std::vector<Word>{0} ||
                       result.direct_buffers != std::vector<Word>{8})) return {};
    if (direct_fetch && (result.direct_images != std::vector<Word>{0} ||
        result.direct_buffers != (scalar_count==1 ? std::vector<Word>{8} : std::vector<Word>{8,12})))
        return {};
    result.direct_fetch = direct_fetch;
    result.procedural = procedural;
    return result;
}

// Direct-only V#s can also be declared by a primitive with no EUD.
// Outside the two direct image layouts, limit this capture path to buffer-only
// layouts. Existing direct programs continue through the direct stage ABI.
inline auto captured_vertex_layout(Address header, std::span<const uint8_t> h) {
    auto layout = indexed_descriptor_layout(header,h,false,true,true);
    if (layout && !layout->words && (layout->procedural || layout->direct_fetch)) return layout;
    if (layout && !layout->words && (layout->direct_buffers.empty() ||
        !layout->direct_images.empty() || !layout->direct_samplers.empty())) layout.reset();
    return layout;
}

inline auto indexed_vertex_layout(Address header, std::span<const uint8_t> h) {
    return indexed_descriptor_layout(header,h,false,false,true);
}

// Direct pixel images still need immutable snapshots when there is no EUD.
inline auto captured_pixel_layout(Address header, std::span<const uint8_t> h) {
    auto layout = indexed_descriptor_layout(header,h,false,true);
    if (layout && !layout->words && layout->direct_images.empty()) layout.reset();
    return layout;
}

inline auto indexed_pixel_layout(Address header, std::span<const uint8_t> h) {
    return indexed_descriptor_layout(header,h,false);
}

inline auto captured_compute_layout(Address header, std::span<const uint8_t> h) {
    return indexed_descriptor_layout(header,h,true,true);
}

inline auto indexed_compute_layout(Address header, std::span<const uint8_t> h) {
    return indexed_descriptor_layout(header,h,true);
}
}
