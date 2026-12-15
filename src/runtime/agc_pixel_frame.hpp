#pragma once
#include "ps5/cpu.hpp"
#include "runtime/agc_topology.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// The primitive writer runs inside the next target preparation. Its
// reservation and lookup share five outer frames with the same returns.
inline bool valid_primitive_frame(cpu::Engine& engine, uint64_t sp, uint64_t bias, bool following = false) {
    if (!sp || sp > UINT64_MAX - 0x1f8 || !bias || bias > UINT64_MAX - 0x263b32) return false;
    auto matches = [&](uint64_t offset, uint64_t parent, uint64_t resume) {
        std::array<uint8_t, 16> data{};
        return engine.memory().read(sp + offset, data) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint64_t, 2>>(data) ==
                   std::array<uint64_t, 2>{sp + parent, bias + resume};
    };
    return matches(0x68, 0x98, 0x24edd) && matches(0x98, 0xd8, 0x1a242) &&
           matches(0xd8, 0x108, 0x261d56) && matches(0x108, 0x178, following ? 0x2623d6 : 0x26236f) &&
           matches(0x178, 0x1f8, 0x263b32);
}

// This writer follows the ten-pair viewport. It returns directly to
// the outer update, skipping the nested target preparation frame.
inline bool valid_outer_writer(cpu::Engine& engine, uint64_t sp, uint64_t dcb, uint64_t bias,
                               uint64_t owner, bool tail = false) {
    if (!sp || sp > UINT64_MAX - 0x1cf || !dcb || !owner || !bias ||
        bias > UINT64_MAX - 0x263b32) return false;
    std::array<uint64_t, 30> frame{};
    std::array<uint8_t, sizeof(frame)> bytes{};
    if (engine.memory().read(sp + 0x68, bytes) != cpu::CopyResult::ok) return false;
    frame = std::bit_cast<decltype(frame)>(bytes);
    auto saved = [&](unsigned offset) { return frame[(offset - 0x68) / 8]; };
    return saved(0x68) == sp + 0x98 && saved(0x70) == bias + (tail ? 0x24ee9 : 0x24edd) &&
           saved(0x98) == sp + 0xd8 && saved(0xa0) == bias + 0x1a242 &&
           saved(0xb8) == dcb && saved(0xd8) == sp + 0x148 &&
           saved(0xe0) == bias + 0x262935 && saved(0x128) == owner &&
           saved(0x130) == owner && saved(0x148) == sp + 0x1c8 &&
           saved(0x150) == bias + 0x263b32;
}

// The source and destination are both produced by checked SH writers.
// Recheck their live headers and the published payload slot after lookup.
inline bool valid_primitive_copy(cpu::Engine& engine, const cpu::Registers& r, uint64_t bias,
                                 uint64_t owner, uint64_t dcb, uint64_t first, uint64_t packet,
                                 bool following = false, bool direct = false,
                                 const NestedSurface* nested = nullptr, uint32_t selector = 0x17,
                                 bool outer = false) {
    constexpr uint64_t header = (uint64_t{0x8c} << 32) | 0xc00c7600;
    auto matches = [&](uint64_t address, uint64_t value) {
        std::array<uint8_t, 8> bytes{};
        return engine.memory().read(address, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(bytes) == value;
    };
    if (!dcb || dcb > UINT64_MAX - 23 || !owner || !first || first >= packet ||
        packet - first < 56 || packet > UINT64_MAX - 56 || ((first | packet) & 3) ||
        r.rsp < 32) return false;
    if (outer) {
        if (!direct || nested || !valid_outer_writer(engine, r.rsp - 32, dcb, bias, owner))
            return false;
    } else if (nested) {
        if (!direct || owner != nested->storage ||
            !valid_nested_writer(engine, r.rsp - 32, dcb, bias, *nested, selector)) return false;
    } else if (direct) {
        if (!valid_direct_writer(engine, r.rsp - 32, dcb, bias, owner)) return false;
    } else if (!valid_primitive_frame(engine, r.rsp - 32, bias, following) ||
               !matches(r.rsp + 0x90, following ? bias + 0x1c839 : dcb) ||
               !matches(r.rsp + 0x98, dcb) || !matches(r.rsp + 0x138, owner) ||
               !matches(r.rsp + 0x140, owner)) return false;
    return r.rbp == r.rsp + 0x48 && r.rdi == packet + 8 && r.rsi == first + 8 && r.rdx == 48 &&
           matches(r.rsp + 8, packet) && matches(r.rsp + 16, r.rdi) &&
           matches(dcb + 16, packet + 56) && engine.gpu_readable(first, 56) &&
           engine.gpu_readable(packet, 56) && matches(first, header) && matches(packet, header);
}

// Both the SH reservation and its payload lookup retain these three frames.
// Only pair each direct resource writer with its own enclosing call site.
inline bool valid_pixel_frame(cpu::Engine& engine, uint64_t sp, uint64_t bias, uint64_t expected_outer = 0) {
    static_assert(std::endian::native == std::endian::little);
    if (!sp || sp > UINT64_MAX - 0x128 || bias > UINT64_MAX - 0x261637) return false;
    auto matches = [&](uint64_t offset, uint64_t parent, uint64_t resume) {
        std::array<uint8_t, 16> data{};
        return engine.memory().read(sp + offset, data) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint64_t, 2>>(data) == std::array<uint64_t, 2>{parent, resume};
    };
    if (!matches(0xf8, sp + 0x128, bias + 0x261637)) return false;
    auto writer = [&](uint64_t inner, uint64_t outer) {
        return (!expected_outer || expected_outer == bias + outer) &&
               matches(0x68, sp + 0xa8, bias + inner) &&
               matches(0xa8, sp + 0xf8, bias + outer);
    };
    return writer(0x25ae3, 0x1d434) || writer(0x256e3, 0x1d46d) || writer(0x255e3, 0x1d4a3);
}

// These two state selections share the reservation trap but use different
// resource writers. A valid frame from the other writer cannot authorize it.
inline bool valid_pixel_writer(cpu::Engine& engine, uint64_t sp, uint64_t bias, uint32_t words) {
    if ((words != 16 && words != 28) || bias > UINT64_MAX - 0x261637) return false;
    return valid_pixel_frame(engine, sp, bias, bias + (words == 28 ? 0x1d46d : 0x1d434));
}

// After the nested draw the guest samples the freshly installed target.
// The global acquire and descriptor writer share these outer frames.
inline bool nested_sample_owner(uint64_t sp, uint64_t bias, uint64_t dcb,
                                const NestedSurface& surface, auto word, bool restored = false) {
    const auto target = surface.target;
    return sp && sp == surface.sp && sp <= UINT64_MAX - 0x198 && bias && bias <= UINT64_MAX - 0x2627d6 &&
           dcb && target && target <= UINT64_MAX - 4 && surface.storage &&
           word(sp + 0xa0) == dcb && word(sp + 0xa8) == target && word(sp + 0xb8) == target &&
           word(sp + 0xc8) == sp + 0xf8 && word(sp + 0xd0) == bias + 0x1a371 &&
           word(sp + 0xe8) == target && word(sp + 0xf8) == sp + 0x128 &&
           word(sp + 0x100) == bias + 0x35ca && word(sp + 0x110) == target &&
           word(sp + 0x128) == sp + 0x198 &&
           (restored ? word(sp + 0x118) == (surface.storage | (4ull << 32)) &&
                       word(sp + 0x178) == surface.storage && word(sp + 0x130) == bias + 0x2627d6
                     : word(sp + 0x118) == surface.storage && word(sp + 0x130) == bias + 0x26279e);
}

// This sampler shares the nested frame layout but carries no storage
// pointer at +0x118. Bind both surfaces through the outer allocation.
inline bool clear_sampler(uint64_t sp, uint64_t bias, uint64_t dcb, uint64_t source,
                          const NestedSurface& next, auto word) {
    const auto owner = next.storage;
    return sp && sp == next.sp && sp <= UINT64_MAX - 0x198 &&
           bias && bias <= UINT64_MAX - 0x262ac2 && dcb && source && next.target &&
           source != next.target && owner && owner <= UINT64_MAX - 0x6df &&
           next.parent_resume == bias + 0x262ac2 && next.resume == bias + 0x261d85 &&
           word(owner + 0x680) == source && word(owner + 0x6d8) == next.target &&
           word(sp + 0xa0) == dcb && word(sp + 0xa8) == source && word(sp + 0xb8) == source &&
           word(sp + 0xc8) == sp + 0xf8 && word(sp + 0xd0) == bias + 0x1a371 &&
           word(sp + 0xe8) == source && word(sp + 0xf8) == sp + 0x128 &&
           word(sp + 0x100) == bias + 0x35ca && word(sp + 0x110) == source &&
           word(sp + 0x118) == 0 && word(sp + 0x128) == sp + 0x198 &&
           word(sp + 0x130) == bias + 0x262aa5 &&
           uint32_t(word(sp + 0x148)) == 11 && word(sp + 0x150) == (144ull << 32) &&
           word(sp + 0x158) == ((11ull << 32) | 2544);
}

// The samplers share the same outer frame. The guest packs the
// sampler index above the owner and two other argument slots. Check
// those fields independently of the inner event and scratch stack.
inline bool static_sampler(uint64_t bias, uint64_t dcb, const NestedSurface& surface, auto word,
                           unsigned index = 0, bool writer = false) {
    struct Input {
        uint32_t slot, target, resume;
    };
    constexpr std::array inputs{
        Input{0x690, 0x2d75c2c, 0x262b7b},
        Input{0x6a0, 0x2d75d9c, 0x262b96},
        Input{0x6d0, 0x2d762a4, 0x262bb1},
    };
    const auto sp = surface.sp, owner = surface.storage;
    if (index >= inputs.size() || !sp || sp > UINT64_MAX - 0x218 || !owner || owner > UINT32_MAX ||
        !bias || bias > UINT32_MAX - 0x2d74300 || dcb != bias + 0x2d74368 ||
        surface.resume != bias + 0x261d85 || surface.parent_resume != bias + 0x262b4e ||
        surface.target != bias + 0x2d76134) return false;
    // Every earlier binding remains installed. The frame itself retains
    // a pointer into only the immediately preceding sampler input.
    for (unsigned i = 0; i <= index; ++i)
        if (word(owner + inputs[i].slot) != bias + inputs[i].target) return false;
    if (writer) {
        if (index != 2 || word(sp + 0x98) != bias + inputs[index].target + 4 ||
            word(sp + 0x48) != sp + 0x88 || word(sp + 0x50) != bias + 0x256e3)
            return false;
    } else if (index && word(sp + 0x98) != bias + inputs[index - 1].target + 4) return false;
    const auto input = bias + inputs[index].target;
    const auto packed = uint64_t(index) << 32;
    return word(owner + 0x6d8) == surface.target &&
           word(owner + 0xd30) == bias + 0x2d77320 &&
           word(sp + 0x88) == sp + 0xc8 && word(sp + 0x90) == bias + (writer ? 0x1a33c : 0x1a2f0) &&
           word(sp + 0xa0) == dcb && word(sp + 0xa8) == input && word(sp + 0xb8) == input &&
           word(sp + 0xc8) == sp + 0xf8 && word(sp + 0xd0) == bias + 0x1a371 &&
           word(sp + 0xe8) == input && word(sp + 0xf8) == sp + 0x128 &&
           word(sp + 0x100) == bias + 0x35ca && word(sp + 0x110) == input &&
           word(sp + 0xc0) == packed && word(sp + 0xf0) == (packed | (bias + 0x2d74300)) &&
           word(sp + 0x118) == (packed | owner) && word(sp + 0x128) == sp + 0x198 &&
           word(sp + 0x130) == bias + inputs[index].resume &&
           uint32_t(word(sp + 0x148)) == 11 && word(sp + 0x150) == (144ull << 32) &&
           word(sp + 0x158) == ((11ull << 32) | 2544) &&
           word(sp + 0x178) == owner && word(sp + 0x180) == owner &&
           word(sp + 0x198) == sp + 0x218 && word(sp + 0x1a0) == bias + 0x263b32;
}

// The next acquire returns through the outer update, one frame shorter.
inline bool outer_sample_owner(uint64_t sp, uint64_t bias, uint64_t dcb,
                               const NestedSurface& surface, auto word) {
    if (!surface.sp || surface.sp > UINT64_MAX - 0x198 || sp != surface.sp + 0x30 ||
        !dcb || !surface.storage || !bias || bias > UINT64_MAX - 0x2d74c60) return false;
    const auto target = bias + 0x2d74c5c;
    return word(sp + 0xa0) == dcb && word(sp + 0xa8) == target && word(sp + 0xb8) == target &&
           word(sp + 0xc8) == sp + 0xf8 && word(sp + 0xd0) == bias + 0x35fa &&
           word(sp + 0xe0) == target && word(sp + 0xe8) == surface.storage &&
           word(sp + 0xf8) == sp + 0x168 && word(sp + 0x100) == bias + 0x2627f8;
}

inline bool nested_sample_writer(uint64_t sp, uint64_t bias, uint64_t dcb,
                                 const NestedSurface& surface, auto word, bool outer = false) {
    return sp && sp <= UINT64_MAX - 32 &&
           (outer ? outer_sample_owner(sp + 32, bias, dcb, surface, word)
                  : nested_sample_owner(sp + 32, bias, dcb, surface, word)) &&
           word(sp + 0x68) == sp + 0xa8 && word(sp + 0x70) == bias + 0x256e3 &&
           word(sp + 0xa8) == sp + 0xe8 && word(sp + 0xb0) == bias + 0x1a33c &&
           word(sp + 0xb8) == (outer ? bias + 0x2d74c60 : surface.target + 4);
}

struct SampleCopy {
    uint64_t source{}, destination{};
    std::array<uint8_t, 64> data{};
    uint64_t pinned{};

    bool pin(cpu::Engine& engine, uint64_t base, uint64_t end) {
        pinned = 0;
        if (!source || source < base || source % 4 || end < source || end - source < 72 ||
            !engine.gpu_readable(source, 72)) return false;
        if (engine.memory().read(source + 8, data) != cpu::CopyResult::ok) return false;
        pinned = source;
        return true;
    }

    bool matches(cpu::Engine& engine, const cpu::Registers& args, uint64_t bias, uint64_t dcb,
                 const NestedSurface& target, uint64_t cursor, auto word, bool outer = false) const {
        constexpr auto header = (12ull << 32) | 0xc0107600;
        decltype(data) live{};
        return source && source == pinned && destination && destination <= UINT64_MAX - 72 &&
               source < destination && destination - source >= 72 && cursor == destination + 72 &&
               args.rsp >= 32 && args.rbp == args.rsp + 0x48 && args.rdi == destination + 8 &&
               args.rsi == source + 8 && args.rdx == data.size() &&
               nested_sample_writer(args.rsp - 32, bias, dcb, target, word, outer) &&
               word(args.rsp + 8) == destination && word(args.rsp + 16) == args.rdi &&
               word(source) == header && word(destination) == header &&
               engine.memory().read(source + 8, live) == cpu::CopyResult::ok && live == data;
    }
};
}
