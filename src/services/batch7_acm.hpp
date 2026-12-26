#pragma once
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstring>
#include <numbers>
#include <stdexcept>
#include <vector>

namespace ps5::services::acm7 {
// AnyPS5 7251c7a8 libSceAcm/Export.cpp:115-141,223-299,382-499,
// 576-714,996-1030,1066-1225. All pointers are guest addresses.
using Memory = cpu::GuestMemory;
using Regs = cpu::Registers;
using Bytes = std::vector<uint8_t>;
using Words = std::vector<uint64_t>;
constexpr uint32_t bad = 0x81940006, full = 0x81940009, alignment = 0x8194000a;
struct Info {
    uint64_t base, offset, capacity;
};
static_assert(sizeof(Info) == 24 && std::endian::native == std::endian::little);

inline bool valid(uint64_t a, size_t n) {
    return a && n && a <= UINT64_MAX - (n - 1);
}
inline bool read(Memory& m, uint64_t a, auto& x) {
    return valid(a, sizeof(x)) && m.read(a, {reinterpret_cast<uint8_t*>(&x), sizeof(x)}) == cpu::CopyResult::ok;
}
inline bool entry(Memory& m, uint64_t list, size_t i, uint64_t& value) {
    return list && list <= UINT64_MAX - i * 8 && read(m, list + i * 8, value);
}

// Separate recording from execution. Stage guest copyouts and their originals
// so a bad destination cannot publish a partial descriptor or batch ID.
struct Writes {
    struct Item {
        uint64_t addr;
        Bytes data, old;
    };
    std::vector<Item> items;
    bool add(Memory& m, uint64_t a, Bytes bytes) {
        if (!valid(a, bytes.size())) return false;
        for (const auto& x : items)
            if (a <= x.addr ? x.addr - a < bytes.size() : a - x.addr < x.data.size())
                throw std::runtime_error("unsupported_acm_output_alias");
        Bytes old(bytes.size());
        if (m.read(a, old) != cpu::CopyResult::ok) return false;
        items.push_back({a, std::move(bytes), std::move(old)});
        return true;
    }
    bool put(Memory& m, uint64_t a, const auto& value) {
        Bytes bytes(sizeof(value));
        std::memcpy(bytes.data(), &value, sizeof(value));
        return add(m, a, std::move(bytes));
    }
    uint32_t commit(Memory& m) {
        for (size_t i = 0; i < items.size(); ++i) {
            if (m.write(items[i].addr, items[i].data) == cpu::CopyResult::ok) continue;
            while (i) {
                auto& x = items[--i];
                if (m.write(x.addr, x.old) != cpu::CopyResult::ok) throw std::runtime_error("acm_rollback_failed");
            }
            return bad;
        }
        return 0;
    }
};
inline uint32_t append(Memory& m, Info info, uint64_t descriptor, const Words& words, Writes& writes) {
    const auto size = words.size() * 8;
    if (info.offset > info.capacity || size > info.capacity - info.offset) return full;
    if (!valid(info.base, info.capacity)) return bad;
    Bytes data(size);
    std::memcpy(data.data(), words.data(), size);
    if (!writes.add(m, info.base + info.offset, std::move(data))) return bad;
    info.offset += size;
    if (!writes.put(m, descriptor, info)) return bad;
    return writes.commit(m);
}

struct Shape {
    uint32_t n, in, out, flags;
    bool real() const { return flags & 1; }
    bool wide() const { return n == 2048; }
    uint64_t input() const { return (n * (in ? 2u : 4u)) >> (real() ? 1 : 0); }
    uint64_t output() const { return n * (out ? 2u : 4u); }
    uint64_t header(size_t count) const {
        auto i = std::countr_zero(n) - 8;
        uint64_t h = (7 + i) << 8;
        if (flags & 8) return h;
        return h | 1ull << 16 | 1ull << (17 + i) | uint64_t(flags & 6) << 20 | uint64_t(real()) << 24 |
               1ull << (in ? 25 : 27) | 1ull << (out ? 26 : 28) | uint64_t(count) << 29;
    }
    uint64_t setup() const { return wide() ? 0x80a : 0xd0a; }
    void record(auto& w, uint64_t a, uint64_t b, uint64_t c, uint64_t d) const {
        bool pair = flags & 2, split = flags & 4;
        w.push_back((pair ? 7 : 6) | (input() >> 8) << 32 | (pair ? (input() / 2) << 48 : 0));
        w.push_back(a);
        if (pair) w.push_back(b);
        w.push_back(10 | ((wide() ? 2 * in : (real() ? 0 : 2) + in) << 8));
        w.push_back(wide() ? 0x60a : real() ? 0xa0a : 0xb0a);
        w.push_back(10 | (((wide() ? 4 : 8) + out) << 8));
        w.push_back((split ? 9 : 8) | (output() >> 8) << 32 | (split ? (output() / 2) << 48 : 0));
        w.push_back(c);
        if (split) w.push_back(d);
    }
};

inline uint32_t encode(Memory& m, const Regs& r) {
    const auto count = uint32_t(r.rdx);
    std::array<uint64_t, 2> tail{};
    if (!r.rdi || !r.r8 || !count || count > INT32_MAX || !r.rsp || r.rsp > UINT64_MAX - 23 ||
        !read(m, r.rsp + 8, tail) || !tail[0])
        return bad;
    Shape s{uint32_t(r.rsi), uint32_t(r.rcx), uint32_t(r.r9), uint32_t(tail[1])};
    if (s.n < 256 || s.n > 2048 || !std::has_single_bit(s.n) || s.in > 1 || s.out > 1 || (s.flags & 3) == 3 ||
        (s.wide() && !s.real()))
        return bad;
    Info info{};
    if (!read(m, r.rdi, info)) return bad;
    const size_t inputs = 1 + bool(s.flags & 2), outputs = 1 + bool(s.flags & 4);
    const auto length = 2 + count * (5 + inputs + outputs);
    if (info.offset > info.capacity || length * 8 > info.capacity - info.offset) return full;
    if (count > 256) throw std::runtime_error("acm_transform_limit");
    Words words{s.header(count), s.setup()};
    words.reserve(length);
    for (size_t i = 0; i < count; ++i) {
        uint64_t a{}, b{}, c{}, d{};
        if (!entry(m, r.r8, i * inputs, a) || (inputs == 2 && !entry(m, r.r8, i * inputs + 1, b)) ||
            (inputs == 1 && !a) || !entry(m, tail[0], i * outputs, c) ||
            (outputs == 2 && !entry(m, tail[0], i * outputs + 1, d)))
            return bad;
        if ((a | b | c | d) & 127) return alignment;
        s.record(words, a, b, c, d);
    }
    Writes writes;
    return append(m, info, r.rdi, words, writes);
}

inline void general_fft(Shape s, const uint8_t* data, uint8_t* bytes) {
    std::vector<std::complex<double>> z(s.n);
    for (unsigned i = 0, j = 0; i < s.n / 2; ++i) {
        if (s.in) {
            _Float16 sample;
            std::memcpy(&sample, data + i * 2, 2);
            z[j] = float(sample);
        } else {
            float sample;
            std::memcpy(&sample, data + i * 4, 4);
            z[j] = sample;
        }
        unsigned bit = s.n / 2;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
    }
    for (unsigned width = 2; width <= s.n; width *= 2) {
        const auto step = std::polar(1.0, -2 * std::numbers::pi / width);
        std::complex<double> w = 1;
        for (unsigned k = 0; k < width / 2; ++k, w *= step) {
            for (unsigned i = k; i < s.n; i += width) {
                const auto delta = w * z[i + width / 2];
                z[i + width / 2] = z[i] - delta;
                z[i] += delta;
            }
        }
    }
    for (unsigned i = 0; i < s.n; ++i) {
        const float sample = float(i == 1 ? z[s.n / 2].real() : i % 2 ? z[i / 2].imag() : z[i / 2].real());
        if (s.out) {
            const _Float16 half = static_cast<_Float16>(sample);
            std::memcpy(bytes + i * 2, &half, 2);
        } else
            std::memcpy(bytes + i * 4, &sample, 4);
    }
}

// Packed real radix-2 transform. Each sub-transform holds only its
// nonnegative bins. DC and Nyquist share slot zero. For each k strictly
// inside the first quadrant, the same butterfly also produces N/2-k
// via conjugate symmetry. Groups of two lanes process even/odd origins.
using Pair = double __attribute__((vector_size(16)));
struct Spectrum {
    Pair r[64], i[64];
};
template <unsigned N> struct Roots {
    double r[N / 4], i[N / 4];
    Roots() {
        const auto step = std::polar(1.0, -2 * std::numbers::pi / N);
        std::complex<double> w = 1;
        for (unsigned k = 0; k < N / 4; ++k, w *= step) {
            r[k] = w.real();
            i[k] = w.imag();
        }
    }
};
template <unsigned N>
inline void real_fft(const float* samples, Spectrum& result, Spectrum& scratch, unsigned start, unsigned offset) {
    if constexpr (N == 4) {
        Pair a{samples[offset], samples[offset + 1]}, b{samples[offset + 64], samples[offset + 65]};
        result.r[start] = a + b;
        result.i[start] = a - b;
        result.r[start + 1] = a;
        result.i[start + 1] = -b;
    } else {
        constexpr unsigned q = N / 4;
        real_fft<N / 2>(samples, scratch, result, start, offset);
        real_fft<N / 2>(samples, scratch, result, start + q, offset + 256 / N);
        static const Roots<N> roots;
        auto r = result.r + start, i = result.i + start;
        const auto er = scratch.r + start, ei = scratch.i + start;
        const auto dc = er[0], ny = ei[0], dc2 = er[q], ny2 = ei[q];
        r[0] = dc + dc2;
        i[0] = dc - dc2;
        r[q] = ny;
        i[q] = -ny2;
        for (unsigned k = 1; k < q; ++k) {
            const auto dr = roots.r[k] * er[q + k] - roots.i[k] * ei[q + k];
            const auto di = roots.i[k] * er[q + k] + roots.r[k] * ei[q + k];
            r[2 * q - k] = er[k] - dr;
            i[2 * q - k] = di - ei[k];
            r[k] = er[k] + dr;
            i[k] = ei[k] + di;
        }
    }
}

inline void fft256(const uint8_t* data, uint8_t* output) {
    float samples[128];
    std::memcpy(samples, data, sizeof(samples));
    // Complex IEEE arithmetic for infinities and NaNs does not obey
    // Hermitian symmetry. Preserve the general kernel for those inputs.
    unsigned exceptional = 0;
    for (float sample : samples)
        exceptional |= !std::isfinite(sample);
    if (exceptional) return general_fft({256, 0, 0, 1}, data, output);
    Spectrum z, scratch;
    real_fft<128>(samples, z, scratch, 0, 0);
    static const Roots<256> roots;
    auto emit = [&](unsigned k, double r, double i) {
        float pair[]{float(r), float(i)};
        std::memcpy(output + 8 * k, pair, 8);
    };
    emit(0, z.r[0][0] + z.r[0][1], z.r[0][0] - z.r[0][1]);
    emit(64, z.i[0][0], -z.i[0][1]);
    for (unsigned k = 1; k < 64; ++k) {
        const auto dr = roots.r[k] * z.r[k][1] - roots.i[k] * z.i[k][1];
        const auto di = roots.i[k] * z.r[k][1] + roots.r[k] * z.i[k][1];
        emit(k, z.r[k][0] + dr, z.i[k][0] + di);
        emit(128 - k, z.r[k][0] - dr, di - z.i[k][0]);
    }
}

// Forward real transforms have n/2 samples followed by zeros. The first
// two output scalars hold DC and Nyquist, then interleaved complex bins.
inline bool transform(Memory& m, Shape s, uint64_t src, uint64_t dst, uint64_t second, Writes& writes) {
    if (!valid(src, s.input())) return false;
    for (auto& x : writes.items)
        if (src <= x.addr ? x.addr - src < s.input() : src - x.addr < x.data.size())
            throw std::runtime_error("unsupported_acm_transform_dependency");
    Bytes data(s.input());
    if (m.read(src, data) != cpu::CopyResult::ok) return false;
    Bytes bytes(s.output());
    general_fft(s, data.data(), bytes.data());
    if (!(s.flags & 4)) return writes.add(m, dst, std::move(bytes));
    auto mid = bytes.begin() + bytes.size() / 2;
    return (!dst || writes.add(m, dst, Bytes(bytes.begin(), mid))) &&
           (!second || writes.add(m, second, Bytes(mid, bytes.end())));
}

// Common single-transform batch. Validate the exact record produced by
// Shape before using fixed-size staging. Keep both guest destinations
// checked and restore the spectrum if publishing the batch ID fails.
inline uint32_t single256(Memory& m, uint64_t src, uint64_t dst, uint64_t id, uint32_t& completed) {
    if ((src | dst) & 127) return alignment;
    std::array<uint8_t, 512> input;
    std::array<uint8_t, 1024> output, previous;
    if (!read(m, src, input)) return bad;
    fft256(input.data(), output.data());
    if (!read(m, dst, previous) || !valid(id, 4)) return bad;
    if (id <= dst ? dst - id < 4 : id - dst < output.size())
        throw std::runtime_error("unsupported_acm_output_alias");
    uint32_t old;
    if (!read(m, id, old) || m.write(dst, output) != cpu::CopyResult::ok) return bad;
    if (m.write(id, std::bit_cast<std::array<uint8_t, 4>>(completed + 1)) != cpu::CopyResult::ok) {
        if (m.write(dst, previous) != cpu::CopyResult::ok) throw std::runtime_error("acm_rollback_failed");
        return bad;
    }
    ++completed;
    return 0;
}

inline uint32_t start(Memory& m, const Regs& r, uint32_t& completed) {
    const auto count = std::max(1u, uint32_t(r.rsi));
    if (count > 256 || completed == UINT32_MAX) throw std::runtime_error("acm_batch_limit");
    Writes writes;
    size_t total = 0, jobs = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t p{};
        Info info{};
        if (!entry(m, r.rdx, i, p) || !read(m, p, info) || info.offset > info.capacity) return bad;
        if (!info.offset) continue;
        if (info.offset % 8 || info.offset > 65536 - total) throw std::runtime_error("unsupported_acm_batch_size");
        total += info.offset;
        std::array<uint64_t, 9> local;
        Words storage;
        if (info.offset != sizeof(local)) storage.resize(info.offset / 8);
        std::span<uint64_t> w = storage.empty() ? std::span<uint64_t>(local) : std::span<uint64_t>(storage);
        if (!valid(info.base, info.offset) ||
            m.read(info.base, {reinterpret_cast<uint8_t*>(w.data()), size_t(info.offset)}) != cpu::CopyResult::ok)
            return bad;
        if (count == 1 && w.size() == 9) {
            constexpr Shape shape{256, 0, 0, 1};
            struct Record {
                std::array<uint64_t, 9> words;
                size_t index;
                void push_back(uint64_t word) { words[index++] = word; }
            } expected{{shape.header(1), shape.setup()}, 2};
            shape.record(expected, w[3], 0, w[8], 0);
            if (local == expected.words) return single256(m, w[3], w[8], r.r8, completed);
        }
        size_t at = 0;
        while (at < w.size()) {
            const auto header = w[at++];
            if ((header & 255) == 16 && header < 1024) continue;
            auto kind = uint8_t(header >> 8);
            if (kind < 7 || kind > 10 || w.size() - at < 8) throw std::runtime_error("unsupported_acm_command");
            const auto begin = at++;
            const auto input = uint32_t(w[at + 2] >> 8), output = uint32_t(w[at + 4] >> 8);
            bool split = uint8_t(w[at + 5]) == 9;
            Shape s{256u << (kind - 7), kind == 10 ? input / 2 : input, output & 1u,
                    1u | (split ? 4u : 0u) | (header >> 16 ? 0u : 8u)};
            if (s.in > 1 || w[begin] != s.setup()) throw std::runtime_error("unsupported_acm_transform");
            const auto first = jobs;
            do {
                const unsigned length = split ? 8 : 7;
                if (w.size() - at < length || ++jobs > 256) throw std::runtime_error("acm_transform_limit");
                auto src = w[at + 1], dst = w[at + 6], second = split ? w[at + 7] : 0;
                Words expected;
                s.record(expected, src, 0, dst, second);
                if (!std::equal(expected.begin(), expected.end(), w.begin() + at))
                    throw std::runtime_error("unsupported_acm_transform_shape");
                if ((src | dst | second) & 127) return alignment;
                if (!transform(m, s, src, dst, second, writes)) return bad;
                at += length;
            } while (at < w.size() && uint8_t(w[at]) == 6);
            if (header != s.header(jobs - first)) throw std::runtime_error("invalid_acm_transform_header");
        }
    }
    if (!writes.put(m, r.r8, completed + 1)) return bad;
    if (auto error = writes.commit(m)) return error;
    ++completed;
    return 0;
}

// A single shared mono input and one filter/output. Preserve both ends of
// the command arena: transform/job words grow up, descriptors grow down.
inline uint32_t reverb(Memory& m, const Regs& r) {
    struct Source {
        uint32_t block, count, channels, format, current, available;
        uint64_t history, inputs;
        uint32_t pending, pad;
    };
    struct Filter {
        uint32_t block, count, channels, format;
        uint64_t meta, buffers;
    };
    struct Output {
        uint32_t block, channels;
        uint64_t samples, workspace, gains, previous;
    };
    struct Buffer {
        uint64_t samples, meta;
    };
    static_assert(sizeof(Source) == 48 && sizeof(Filter) == 32 && sizeof(Output) == 40);
    Source s{};
    Filter f{};
    Output o{};
    Buffer history{}, filter{};
    Info info{};
    uint64_t outputs{}, p{}, input{}, workspace{}, samples{};
    uint32_t gain = 0x3f800000;
    if (!r.rdi || uint32_t(r.rsi) != 1 || !r.r8 || !uint32_t(r.rcx) || !read(m, r.rdx, s) || s.block < 128 ||
        s.block > 1024 || !std::has_single_bit(s.block) || !s.count || !s.channels || s.channels > 256 ||
        s.format > 1 || (s.available && s.current > s.count) || !s.history || !s.inputs || !r.rsp ||
        r.rsp > UINT64_MAX - 15 || !read(m, r.rsp + 8, outputs) || !read(m, r.r8, p) || !read(m, p, f) ||
        !f.count || !f.channels || f.block != s.block || f.format > 1 || !read(m, outputs, p) || !read(m, p, o) ||
        o.block != s.block || o.channels != std::max(s.channels, f.channels))
        return bad;
    if (uint32_t(r.rcx) != 1 || s.channels != 1 || f.channels != 1)
        throw std::runtime_error("unsupported_acm_reverb_channels");
    if (!read(m, s.history, p) || !read(m, p, history) || !history.samples || history.meta ||
        !read(m, s.inputs, input) || !input || !read(m, f.buffers, p) || !read(m, p, filter) || !filter.samples ||
        !read(m, o.workspace, workspace) || !workspace || !read(m, o.samples, samples) || !samples ||
        !read(m, r.rdi, info) || (r.r9 && !read(m, r.r9, gain)))
        return bad;
    const auto stride = s.block * (s.format ? 4u : 8u);
    if (s.count > UINT32_MAX / stride || !valid(history.samples, s.count * stride) || s.available == UINT32_MAX)
        return bad;
    if (((input | history.samples | filter.samples | workspace | samples) & 127) || ((filter.meta | f.meta) & 3))
        return alignment;
    s.current = (!s.available || !s.current ? s.count : s.current) - 1;
    s.available = std::min(s.available + 1, s.count);
    Shape fft{s.block * 2, 0, s.format, 9};
    Words words{fft.header(1), fft.setup()};
    fft.record(words, input, 0, history.samples + s.current * stride, 0);
    Bytes descriptor(0x280);
    if (info.capacity < descriptor.size() || info.offset > info.capacity - descriptor.size() ||
        info.capacity - descriptor.size() - info.offset < (words.size() + 6) * 8)
        return full;
    if (!valid(info.base, info.capacity)) return bad;
    info.capacity -= descriptor.size();
    auto put = [&](size_t offset, auto x) { std::memcpy(descriptor.data() + offset, &x, sizeof(x)); };
    const auto length = std::min(f.count, s.available);
    put(0, history.samples);
    put(8, filter.samples);
    put(0x48, length);
    put(0x4c, length);
    put(0x88, filter.meta);
    put(0xc8, s.current * stride);
    put(0x108, f.meta);
    put(0x148, s.count * stride);
    put(0x14c, UINT32_MAX);
    put(0x174, fft.n);
    put(0x178, uint32_t(!s.format) + 2u * uint32_t(!f.format));
    put(0x17c, 2u);
    put(0x180, workspace);
    put(0x1c0, gain);
    put(0x200, samples);
    words.insert(words.end(), {(1ull << 63) | uint64_t(11 + std::countr_zero(s.block / 128)) << 8,
                               0x028000000000000dull, info.base + info.capacity,
                               s.block == 1024 || filter.meta || f.meta ? 0x1000aull : 0x1030aull, 0x10a, 0x20a});
    Writes writes;
    if (!writes.add(m, info.base + info.capacity, std::move(descriptor)) || !writes.put(m, r.rdx, s)) return bad;
    return append(m, info, r.rdi, words, writes);
}
} // namespace ps5::services::acm7
