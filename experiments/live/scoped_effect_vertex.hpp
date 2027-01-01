#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile::scoped_detail {

struct ScopedEffectVertex {
    std::array<float,4> position{}, color{};
    std::array<float,2> uv{};
    float opacity{1};
};

inline void require_vertex(bool ok) {
    if (!ok) throw std::runtime_error("unsupported_scoped_effect_vertex");
}

struct ColorAdjustment {
    std::array<float,4> bias{}, scale{};
};

// Legacy GFX10 MAD and MAC round the product before adding. Avoid
// contraction on both the vertex position and the pixel color paths.
inline float effect_mad(float a, float b, float c) {
    const volatile float product = a*b;
    return product+c;
}

enum class EffectParameter { uv, rgba };

// GFX10 wave64 primitive shader for one primitive. Straight
// line arithmetic only. Resolve guest loads through the caller's ownership
// and read-after-write checks, never by dereferencing the encoded pointers.
inline ScopedEffectVertex run_effect_lane(std::span<const uint8_t> program,
        std::span<const uint32_t> user, unsigned lane, auto&& input,
        uint32_t vertex_id, EffectParameter parameter, ColorAdjustment* adjustment = nullptr) {
    using W = uint32_t;
    using Q = uint64_t;
    require_vertex(lane < 3 && user.size() <= 32 && !(program.size() & 3));
    std::array<W,128> s{}, v{};
    std::array<bool,128> scalar{}, vector{};
    auto set = [&](unsigned i, W x) {
        require_vertex(i < 102 || i == 106 || i == 107 || i == 124 || i == 126 || i == 127);
        s[i] = x;
        scalar[i] = true;
    };
    auto pair = [&](unsigned i, Q x) {
        require_vertex(!(i & 1));
        set(i, W(x));
        set(i+1, W(x >> 32));
    };
    auto put = [&](unsigned i, W x) {
        require_vertex(i < v.size());
        v[i] = x;
        vector[i] = true;
    };
    auto vg = [&](unsigned i) {
        require_vertex(i < v.size() && vector[i]);
        return v[i];
    };
    auto sg = [&](unsigned i) {
        require_vertex(i < s.size() && scalar[i]);
        return s[i];
    };
    auto wide = [&](unsigned i) {
        require_vertex(!(i & 1));
        return Q(sg(i)) | (Q(sg(i+1)) << 32);
    };
    auto next = [&] {
        require_vertex(program.size() >= 4);
        W x;
        std::memcpy(&x, program.data(), 4);
        program = program.subspan(4);
        return x;
    };
    auto src = [&](unsigned i) -> W {
        if (i < 128) return sg(i);
        if (i <= 192) return i - 128;
        if (i <= 208) return 192 - i;
        if (i == 242) return 0x3f800000;
        if (i == 255) return next();
        require_vertex(i >= 256);
        return vg(i - 256);
    };
    auto load = [&](Q address, size_t bytes) {
        require_vertex(address && !(address & 3) && address <= (Q{1}<<48) - bytes);
        auto data = input(address, bytes);
        require_vertex(data.size() == bytes);
        std::array<W,16> out{};
        require_vertex(bytes <= sizeof(out));
        std::memcpy(out.data(), data.data(), bytes);
        return out;
    };
    auto address = [&](unsigned base, Q offset, size_t bytes) {
        const W high = sg(base+1), count = sg(base+2), control = sg(base+3);
        const Q stride = high >> 16;
        const Q extent = count * (stride ? stride : 1);
        require_vertex(stride < 0x4000 && !(control & ~0x3007ffffu) &&
                       offset <= extent && bytes <= extent-offset);
        return (sg(base) | (Q(high & 0xffff) << 32)) + offset;
    };
    auto as_float = [](W x) {
        const auto f = std::bit_cast<float>(x);
        require_vertex(std::isfinite(f));
        return f;
    };

    auto mad = [&](W a, W b, W c) {
        return std::bit_cast<W>(effect_mad(as_float(a),as_float(b),as_float(c)));
    };

    set(3, 0x103);
    for (unsigned i = 0; i < user.size(); ++i) set(8+i, user[i]);
    put(0, (1u<<10) | (2u<<20));
    // V_CNDMASK and primitive connectivity use local lanes. Only the
    // vertex ID used for guest fetches advances through the draw.
    put(5, vertex_id);
    put(8, 0); // instance zero
    bool allocated{}, primitive{}, position{}, color{}, secondary{}, scc{}, compared{};
    bool bias{}, scale{};
    ScopedEffectVertex result;
    for (unsigned step = 0; step < 256; ++step) {
        const auto word = next(), op = word >> 16;
        const unsigned dst = (word >> 16) & 127, x = word & 255, y = (word >> 8) & 255;
        if (word == 0xbf810000) {
            require_vertex(primitive && position && color && secondary &&
                           (!adjustment || (bias && scale)));
            return result;
        }
        if (op == 0xbfa0 || op == 0xbf8c || op == 0xbf80) continue;
        if (word == 0xbf900009) {
            require_vertex(!allocated && sg(124) == 0x1003);
            allocated = true;
        } else if (op == 0xf800) {
            const auto args = next();
            if ((word & 0xffff) == 0x941) {
                require_vertex(allocated && !primitive && !args && wide(126) == 1 &&
                               vg(0) == ((1u<<10) | (2u<<20)));
                primitive = true;
                continue;
            }
            require_vertex(primitive && wide(126) == 7);
            auto emit = [&](auto& output, bool& done) {
                require_vertex(!done);
                for (unsigned i = 0; i < output.size(); ++i)
                    output[i] = as_float(vg((args >> (8*i)) & 255));
                done = true;
            };
            switch (word & 0xffff) {
            case 0x8cf: emit(result.position, position); break;
            case 0x20f: emit(result.color, color); break;
            case 0x213:
                require_vertex(parameter == EffectParameter::uv);
                emit(result.uv, secondary);
                break;
            case 0x21f: {
                require_vertex(parameter == EffectParameter::rgba);
                std::array<float,4> rgba;
                emit(rgba, secondary);
                result.opacity = rgba[3];
                break;
            }
            case 0x22f:
                require_vertex(adjustment && parameter == EffectParameter::rgba);
                emit(adjustment->bias, bias);
                break;
            case 0x23f:
                require_vertex(adjustment && parameter == EffectParameter::rgba);
                emit(adjustment->scale, scale);
                break;
            default: require_vertex(false);
            }
        } else if ((word & 0xff000000u) == 0xf4000000u) {
            // SMEM scalar and scalar-buffer loads, no signed displacements.
            const auto args = next(), operation = (word >> 18) & 63;
            const unsigned base = (word & 63) * 2, dest = (word >> 6) & 127;
            require_vertex(!(word & 0x3e000) && !(args & 0x01f00000) &&
                           (operation <= 4 || operation == 12));
            const unsigned count = 1u << (operation & 7);
            const Q offset = Q(args & 0xfffff) + (args >> 25 == 125 ? 0 : sg(args >> 25));
            const Q base_address = operation == 12 ? address(base, offset, count * 4) : wide(base);
            require_vertex(base_address < (Q{1} << 48));
            const auto values = load(base_address + (operation == 12 ? 0 : offset), count * 4);
            for (unsigned i = 0; i < count; ++i) set(dest+i, values[i]);
        } else if (op == 0xbf06) {
            require_vertex(x != 255 || y != 255);
            const auto a = src(x);
            scc = a == src(y);
            compared = true;
        } else if ((word >> 23) == 0x17d && (y == 3 || y == 4)) {
            if (y == 3) set(dst, src(x));
            else pair(dst, x < 128 ? wide(x) : Q(int64_t(std::bit_cast<int32_t>(src(x)))));
        } else if ((word >> 30) == 2) {
            const auto operation = word >> 23;
            if (operation == 0x10a || operation == 0x10b) {
                require_vertex(compared && x < 128 && y != 255);
                if (operation == 0x10a) set(dst, scc ? sg(x) : src(y));
                else {
                    require_vertex(y == 128);
                    pair(dst, scc ? wide(x) : 0);
                }
                continue;
            }
            compared = false;
            require_vertex(x != 255 || y != 255);
            const auto a = src(x), b = src(y);
            switch (operation) {
            case 0x103: set(dst, a - b); break;
            case 0x10e: set(dst, a & b); break;
            case 0x110: set(dst, a | b); break;
            case 0x11e: set(dst, a << (b & 31)); break;
            case 0x121: pair(dst, (x == 193 ? UINT64_MAX : wide(x)) >> (b & 63)); break;
            case 0x127: {
                const auto width = (b >> 16) & 127;
                require_vertex(width <= 32);
                set(dst, (a >> (b & 31)) & W((Q{1} << width) - 1));
                break;
            }
            case 0x129: {
                const auto width = (b >> 16) & 127;
                require_vertex(width <= 64);
                pair(dst, (wide(x) >> (b & 63)) & (width == 64 ? UINT64_MAX : (Q{1} << width) - 1));
                break;
            }
            case 0x131: set(dst, (a << 4) + b); break;
            default: require_vertex(false);
            }
        } else {
            require_vertex(primitive && wide(126) == 7);
            const unsigned dest = (word >> 17) & 255;
            if ((word & 0xfe01fe00) == 0x7e000200) put(dest, src(word & 511));
            else if (word == 0xe0082000 || word == 0xe0042000 || word == 0xe00c2000) {
                const auto args = next();
                require_vertex(!(args & 0x00e00000));
                const unsigned base = ((args >> 16) & 31) * 4, out = (args >> 8) & 255;
                const unsigned count = ((word >> 18) & 3) + 1;
                const W control = sg(base+3), format = (control >> 12) & 127;
                const Q stride = sg(base+1) >> 16, index = vg(args & 255);
                const Q offset = stride * index + src(args >> 24);
                const unsigned size = format == 56 ? 4 : count * 4;
                require_vertex(stride && index < sg(base+2) && (args >> 24) != 255);
                const auto values = load(address(base, offset, size), size);
                require_vertex((count == 3 && format == 74) || (count == 2 && format == 64) ||
                               (count == 4 && (format == 56 || format == 77)));
                for (unsigned i = 0; i < count; ++i) {
                    const auto channel = (control >> (3*i)) & 7;
                    require_vertex(channel >= 4 && channel-4 < count);
                    const auto j = channel-4;
                    put(out+i, format == 56 ? std::bit_cast<W>(float((values[0] >> (8*j)) & 255) / 255.f) : values[j]);
                }
            } else if ((word & 0xffffff00) == 0xd5010000 || (word & 0xffffff00) == 0xd5410000) {
                const auto args = next();
                const auto a = args & 511, b = (args >> 9) & 511, c = args >> 18;
                require_vertex(c < 512 && a != 255 && b != 255 && c != 255);
                if ((word >> 16) == 0xd501) put(x, (wide(c) & (1u << lane)) ? src(b) : src(a));
                else put(x, mad(src(a), src(b), src(c)));
            } else if ((word >> 25) == 0x21) { // V_MADAK_F32, SGPR * VGPR + literal
                require_vertex((word & 511) < 102);
                const W addend = next();
                put(dest, mad(sg(word & 511), vg((word >> 9) & 255), addend));
            } else if ((word & 0xfe01ff00) == 0x7e001100) { // V_CVT_I32_F32, VGPR
                const float value = as_float(vg(x));
                // Only admit the interval where truncation needs no saturation.
                require_vertex(value >= -0x1p31f && value < 0x1p31f);
                put(dest, W(int32_t(value)));
            } else if ((word >> 25) == 0x1a) { // V_LSHLREV_B32, inline shift
                const W shift = (word & 511) - 128;
                require_vertex(shift < 32);
                put(dest, vg((word >> 9) & 255) << shift);
            } else if (word == 0xdc388000) { // GLOBAL_LOAD_DWORDX4, no modifiers
                // AnyPS5 7251c7a8 readAddressOperands: SGPR pair plus
                // zero-extended VGPR byte offset. Reject full vector addresses.
                const W args = next(), base = (args >> 16) & 127, out = args >> 24;
                require_vertex(!(args & 0x0080ff00) && base < 102 && out <= v.size()-4);
                const Q pointer = wide(base);
                require_vertex(pointer < (Q{1} << 48));
                const auto values = load(pointer + vg(args & 255),16);
                for (unsigned i=0; i<4; ++i) put(out+i,values[i]);
            } else if ((word >> 25) == 0x1f) {
                put(dest, mad(src(word & 511), vg((word >> 9) & 255), vg(dest)));
            } else require_vertex(false);
        }
    }
    throw std::runtime_error("unsupported_scoped_effect_vertex");
}

inline ScopedEffectVertex run_effect_vertex(std::span<const uint8_t> program,
        std::span<const uint32_t> user, unsigned lane, auto&& input, uint32_t first = 0) {
    require_vertex(first <= UINT32_MAX - lane);
    return run_effect_lane(program,user,lane,input,first+lane,EffectParameter::uv);
}
}
