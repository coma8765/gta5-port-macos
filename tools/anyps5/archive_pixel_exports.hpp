#pragma once

#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <bit>
#include <cmath>
#include <optional>

namespace archive_graphics {
// An all-zero word is valid in every packed format but identifies none.
// Keep it distinct from both a typed conversion and an unknown register.
inline constexpr unsigned packed_zero = ~0u;

// SPI_SHADER_COL_FORMAT indexes EXPs. CB_SHADER_MASK enumerates their
// physical slots, which need not be contiguous. Keep raw analysis (no
// formats) separate from a draw with an explicitly disabled format.
struct PixelRequest {
    std::optional<unsigned> formats;
    std::optional<unsigned> shader_mask, target_mask;
    std::array<std::optional<unsigned>,8> color_info{};
    struct Attachment {
        unsigned lo, hi, dims;
        bool operator==(const Attachment&) const = default;
    };
    std::array<Attachment,8> attachments{};

    static std::optional<Attachment> attachment(auto get, unsigned slot) {
        const auto lo = get(0xa318 + slot*15), hi = get(0xa390 + slot);
        const auto dims = get(0xa3b0 + slot);
        if (!lo || !hi || *hi > 255 || (!*lo && !*hi) || !dims || *dims >> 28)
            return std::nullopt;
        return Attachment{*lo,*hi,*dims};
    }

    std::array<unsigned,32> routes{}, vertex_masks{};
    unsigned attributes{}, input_enable{}, input_address{};
    bool linked{}, verified_draw{};
    std::optional<unsigned> float_mode; // SPI_SHADER_PGM_RSRC1_PS
    unsigned wave_size{}; // zero until this draw supplies SPI_PS_IN_CONTROL
    std::vector<uint32_t> users{};
    std::span<const ps5::gpu::Snapshot> memory{};

    uint64_t base{}; // exact active PS entry for this allocation only
    uint64_t wave_entry{}; // active PS when the width was decoded, never a verified base

    uint64_t width_only_entry{}; // immutable automatic draw, no resource authority

    static uint64_t active_pixel(auto get) {
        const auto lo = get(0x2c08), hi = get(0x2c09);
        if (!lo || !hi || *hi > 255) return 0;
        return (uint64_t(*hi) << 40) | (uint64_t(*lo) << 8);
    }

    // Only the initialized prefix of this draw's declared PS user bank
    // may supply descriptor roots. Never fill missing registers with zero.
    void resources(auto get, std::span<const ps5::gpu::Snapshot> snapshots) {
        width_only_entry = 0;
        // Identical program bytes can use different compressed formats.
        // Before replacing any resources, check the verified export order
        // and its physical destinations, even for an empty user bank.
        if (verified_draw) {
            if (!formats || !shader_mask || !target_mask || get(0xa1c5) != formats ||
                get(0xa08f) != shader_mask || get(0xa08e) != target_mask)
                throw std::runtime_error("stale pixel destination state");
            for (unsigned slot = 0; slot < 8; ++slot) {
                if (!((*shader_mask >> (4*slot)) & 15)) continue;
                if (!color_info[slot] || get(0xa31c + slot*15) != color_info[slot] ||
                    attachment(get,slot) != attachments[slot])
                    throw std::runtime_error("stale pixel destination state");
            }
        }
        base = 0;
        // Rebinding resources cannot supply a new width to old draw state.
        // Check before any early return, including draws without user data.
        if (wave_size) {
            const auto control = get(0xa1b6);
            if (!wave_entry || active_pixel(get) != wave_entry || !control ||
                *control != (attributes | (wave_size == 32 ? 0x8000u : 0u)))
                wave_size = 0;
        }
        users.clear();
        memory = snapshots;
        const auto state = get(0x2c0b);
        if (!state) return;
        const unsigned count = ((*state >> 1) & 31) | ((*state >> 22) & 32);
        if (count > 32) return;
        for (unsigned n = 0; n < count; ++n) {
            const auto word = get(0x2c0c+n);
            if (!word) break;
            users.push_back(*word);
        }
    }
};

inline PixelRequest pixel_request(auto get, const std::array<unsigned,32>& vertex_masks,
                                  bool fixed_float_target = false) {
    PixelRequest r;
    r.formats = get(0xa1c5);
    if (const auto rsrc = get(0x2c0a)) r.float_mode = (*rsrc >> 12) & 255u;
    r.shader_mask = get(0xa08f);
    r.target_mask = get(0xa08e);
    if (!r.formats || r.shader_mask.has_value() != r.target_mask.has_value())
        throw std::runtime_error("missing pixel render state");
    for (unsigned n = 0; n < 8; ++n)
        r.color_info[n] = get(0xa31c + 15*n);
    // Older generated triangle fixtures specify the SPI format only.
    // The diagnostic itself provides their single fixed float destination.
    if (!r.shader_mask) {
        if (!fixed_float_target || std::ranges::any_of(r.color_info, [](auto v){ return v.has_value(); }))
            throw std::runtime_error("missing pixel destination masks");
        r.shader_mask = r.target_mask = 15;
        r.color_info[0] = (14u << 2) | (7u << 8);
    }
    r.linked = true;
    r.vertex_masks = vertex_masks;
    r.input_enable = get(0xa1b3).value_or(0);
    r.input_address = get(0xa1b4).value_or(0);
    if (const auto control = get(0xa1b6)) {
        r.attributes = *control & ~0x8000u;
        if (r.attributes > 32) throw std::runtime_error("unsupported_pixel_inputs");
        r.wave_size = (*control & 0x8000u) ? 32 : 64;
        r.wave_entry = PixelRequest::active_pixel(get);
    }
    for (unsigned n = 0; n < 32; ++n)
        r.routes[n] = get(0xa191+n).value_or(~0u);
    return r;
}

// Only reduced draws may use this stricter path. Fixture inspection has
// no attachment addresses and must never establish a draw association.
inline PixelRequest draw_pixel_request(auto get, const std::array<unsigned,32>& varyings) {
    auto r = pixel_request(get, varyings);
    r.verified_draw = true;
    if (!r.wave_entry) r.wave_size = 0;
    if (!get(0xa1b3) || !get(0xa1b4) || !get(0xa1b6) || r.attributes > 32)
        throw std::runtime_error("missing or unsupported pixel interpolation state");
    for (unsigned n = 0; n < r.attributes; ++n) {
        const auto route = r.routes[n];
        if ((route & ~0x41fu) || !varyings[route & 31])
            throw std::runtime_error("unmatched pixel interpolation route");
    }
    unsigned formats = *r.formats;
    for (unsigned slot = 0; slot < 8; ++slot) {
        if (!((*r.shader_mask >> (4*slot)) & 15)) continue;
        if (!(formats & 15) || (formats & 15) > 9)
            throw std::runtime_error("invalid pixel format for shader mask");
        formats >>= 4;
        const auto target = PixelRequest::attachment(get,slot);
        if (!r.color_info[slot] || !target)
            throw std::runtime_error("missing or invalid pixel attachment metadata");
        r.attachments[slot] = *target;
    }
    if (formats || !*r.shader_mask)
        throw std::runtime_error("pixel format and shader mask disagree");
    return r;
}

// Formats are SPI nibbles in export order. The pipeline must apply
// write_mask in physical attachment order, one RGBA nibble per slot.
struct PixelStageBuilder : MetalStage {
    unsigned formats{}, write_mask{}, flat_inputs{};

    bool specialized() const {
        return std::ranges::any_of(reads, [](const Read& r){ return r.predicate.has_value(); });
    }
};

// Inline operands are raw DWORDs. A binary64 product has enough bits
// for the exact product of a finite binary32 fraction and a 16-bit scale.
inline uint32_t pack_constant(unsigned mode, uint32_t bits) {
    if (mode == 7) return std::min(bits,65535u);
    if (mode == 8) return std::clamp(std::bit_cast<int32_t>(bits),-32768,32767) & 65535u;
    const double x = std::bit_cast<float>(bits);
    if (std::isnan(x)) return 0;
    const double p = mode == 6 ? std::clamp(x,-1.0,1.0) * 32767 : std::clamp(x,0.0,1.0) * 65535;
    const int low = static_cast<int>(std::floor(p));
    return (low + (p-low > 0.5 || (p-low == 0.5 && (low & 1)))) & 65535u;
}

struct PixelExports {
    unsigned seen{};
    bool done{};
    std::string fields;

    // Subset of DecodeColorFormatRaw. The mapping selects a logical
    // export lane for each physical component, including for write masks.
    // Reject formats requiring a separate packed-target merge.
    static unsigned channels(unsigned info, unsigned mode, unsigned& mapping) {
        const unsigned format = (info >> 2) & 31, number = (info >> 8) & 7;
        const auto swap = (info >> 11) & 3;
        if (swap) {
            if (format == 1 || format == 2 || format == 4) mapping = 0xe4 | swap;
            else if ((format == 3 || format == 5) && swap == 1) mapping = 0xec;
            else if (format == 12) mapping = swap == 1 ? 0xc6 : swap == 2 ? 0x1b : 0x93;
            else return 0;
        }
        if (mode == 8) return number == 5 && format == 4 ? 1 : 0; // R32_SINT
        if (mode == 7 && number != 4) return 0;
        if (mode != 7 && number != 0 && number != 1 && number != 7) return 0;
        switch (format) {
        case 1: return number != 7 ? 1 : 0; // R8
        case 2: return 1; // R16
        case 3: return number != 7 ? 3 : 0; // RG8
        case 4: return number == 7 || number == 4 ? 1 : 0; // R32
        case 5: return 3; // RG16
        case 10: return number != 7 ? 15 : 0; // RGBA8
        case 11: return number == 7 || number == 4 ? 3 : 0; // RG32
        case 12: return 15; // RGBA16
        case 14: return number == 7 || number == 4 ? 15 : 0; // RGBA32
        default: return 0;
        }
    }

    void finish(const PixelRequest& request, unsigned pc) const {
        if (!done) throw std::runtime_error("missing final pixel export at byte " + std::to_string(pc));
        if (!request.shader_mask || !request.target_mask) return;
        unsigned index = 0;
        for (unsigned slot = 0; slot < 8; ++slot) {
            const unsigned channels = (*request.shader_mask >> (4*slot)) & 15;
            if (!channels) continue;
            if ((channels & (*request.target_mask >> (4*slot))) && !(seen & (1u << index)))
                throw std::runtime_error("missing enabled pixel export at byte " + std::to_string(pc));
            ++index;
        }
    }

    void emit(const ShaderRecompiler::RdnaInstruction& i, const PixelRequest& request,
              const std::array<unsigned,256>& packed, PixelStageBuilder& stage,
              std::string& body, auto read) {
        const unsigned index = i.exportTarget, mask = i.exportEnableMask;
        auto fail = [&](const char* why) {
            throw std::runtime_error(std::string(why) + " at byte " + std::to_string(i.programCounter));
        };
        if (index > 8 || !mask || (mask & ~15u) || (seen & (1u << index)))
            fail("invalid pixel export target or mask");
        if (i.exportValidMask != (seen == 0) || done) fail("invalid pixel export flags");
        // A linked varying layout and explicit SPI format can be tested
        // without attachments. A verified draw or any destination metadata
        // still requires complete routing state.
        const bool destination = request.verified_draw ||
            request.shader_mask || request.target_mask ||
            std::ranges::any_of(request.color_info, [](auto v){ return v.has_value(); });
        if (index == 8) {
            // MRTZ.X is a raw float depth value. Inspect only a leading
            // depth export followed by color. A bound draw would also
            // need DB export enables and the viewport depth clamp range.
            if (seen || i.exportIsLast || i.exportIsCompressed || mask != 1)
                fail("invalid pixel depth export target or mask");
            if (request.linked || destination || request.formats)
                fail("missing pixel render state for depth export");
            fields += "    float depth [[depth(any)]];\n";
            body += "    out.depth = as_type<float>(" + read(i.source0) + ");\n";
            seen |= 1u << index;
            return;
        }
        if ((request.linked && !request.formats) ||
            (destination && (!request.formats || !request.shader_mask || !request.target_mask)))
            fail("missing pixel render state");
        seen |= 1u << index;
        done = i.exportIsLast;

        // Infer a diagnostic mode only from the reaching pack operations
        // or an enabled Z/W that requires 32_ABGR. XY alone can be GR or AR.
        unsigned mode = request.formats ? (*request.formats >> (4*index)) & 15 : 0;
        if (request.formats && !mode) fail("missing pixel export format");
        if (i.exportIsCompressed) {
            for (unsigned pair = 0; pair < 2; ++pair) {
                if (!(mask & (3u << (2*pair)))) continue;
                const auto kind = packed.at(pair ? i.source1.reg : i.source0.reg);
                if (kind == packed_zero) continue;
                if (kind && mode && mode != kind) fail("unsupported pixel packing/format mismatch");
                if (!request.formats && !kind) fail("missing pixel render state for packed export");
                if (kind) mode = kind;
            }
            if (!mode) fail("missing pixel render state for packed export");
            if (mode < 4 || mode > 8) fail("unsupported pixel compressed format");
        } else {
            if (!request.formats && (mask & 12)) mode = 9;
            if (!mode) fail("missing pixel render state for partial export");
            if (mode != 1 && mode != 2 && mode != 3 && mode != 9)
                fail("unsupported pixel uncompressed format");
            if (mask & ~(mode == 1 ? 1u : mode == 9 ? 15u : 3u))
                fail("invalid pixel export channel mask");
        }
        stage.formats |= mode << (4*index);
        unsigned slot = index, mapping = 0xe4;
        unsigned writes = mode == 3 ? (mask & 1) | ((mask & 2) << 2) : mask;
        if (request.shader_mask) {
            unsigned ordinal = 0;
            for (slot = 0; slot < 8; ++slot)
                if (((*request.shader_mask >> (4*slot)) & 15) && ordinal++ == index) break;
            if (slot == 8) fail("invalid pixel export routing");
            const unsigned enabled = ((*request.shader_mask & *request.target_mask) >> (4*slot)) & 15;
            if (request.verified_draw && !enabled) fail("disabled pixel export target");
            if (request.verified_draw && (enabled & ~writes))
                fail("pixel export and enabled masks disagree");
            writes &= enabled;
            if (!request.color_info[slot]) fail("missing pixel destination format");
            const auto available = channels(*request.color_info[slot],mode,mapping);
            if (!available) fail("unsupported pixel destination format or mapping");
            unsigned physical = 0, routed = 0;
            for (unsigned lane = 0; lane < 4; ++lane) {
                const unsigned logical = 1u << ((mapping >> (2*lane)) & 3);
                if ((available & (1u << lane)) && (writes & logical)) {
                    physical |= 1u << lane;
                    routed |= logical;
                }
            }
            if (request.verified_draw && writes != routed)
                fail("pixel mask misses destination channels");
            writes = physical;
        }
        stage.write_mask |= writes << (4*slot);

        const auto name = "color" + std::to_string(slot);
        const std::string type = mode == 7 ? "uint4" : mode == 8 ? "int4" : "float4";
        fields += "    " + type + " " + name + " [[color(" + std::to_string(slot) + ")]];\n";
        body += "    out." + name + " = ";
        if (i.exportIsCompressed) {
            auto pair = [&](unsigned enabled, const auto& source) -> std::string {
                if (!(mask & enabled)) return mode == 7 ? "uint2(0u)" : mode == 8 ? "int2(0)" : "float2(0.0f)";
                const auto bits = read(source);
                switch (mode) {
                case 4: return "float2(as_type<half2>(" + bits + "))";
                case 5: return "float2(as_type<ushort2>(" + bits + ")) / 65535.0f";
                case 6: return "max(float2(-1.0f), float2(as_type<short2>(" + bits + ")) / 32767.0f)";
                case 7: return "uint2(as_type<ushort2>(" + bits + "))";
                default: return "int2(as_type<short2>(" + bits + "))";
                }
            };
            body += type + "(" + pair(3,i.source0) + ", " + pair(12,i.source1) + ")";
        } else {
            std::array<std::string,4> values{"0u","0u","0u","0u"};
            const std::array operands{i.source0,i.source1,i.source2,i.source3};
            for (unsigned lane = 0; lane < 4; ++lane)
                if (mask & (1u << lane)) values[mode == 3 && lane == 1 ? 3 : lane] = read(operands[lane]);
            body += "as_type<float4>(uint4(" + values[0] + ", " + values[1] + ", " +
                    values[2] + ", " + values[3] + "))";
        }
        if (mapping != 0xe4) {
            body += ".";
            for (unsigned lane = 0; lane < 4; ++lane) body += "xyzw"[(mapping >> (2*lane)) & 3];
        }
        body += ";\n";
    }
};
}
