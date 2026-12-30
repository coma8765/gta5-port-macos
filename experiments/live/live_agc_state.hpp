#pragma once

#include "scoped_append.hpp"
#include "services/agc7_data.hpp"
#include "services/agc_measured.hpp"
#include "services/scoped_fusion.hpp"

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8, Command/src/RegisterDefaults.cpp. The interactive
// profile initializes v13 only. Internal bank zero overrides public CX.
// Unmeasured entries use the same zero as gaps in the sparse table.
inline uint32_t live_default_cx(cpu::GuestMemory& memory, const cpu::Registers& r,
                                std::array<uint32_t, 2> versions = {13, 0}) {
    using namespace services::agc_measured;
    struct State {
        std::array<uint32_t, 1025> words{};
        uint32_t last{};
        constexpr void add(uint32_t offset, uint32_t value) {
            words.at(offset) = value;
            last = std::max(last, offset);
        }
    };
    static constexpr auto v13 = [] {
        State result;
        auto merge = [&](const auto& records) {
            for (const auto& record : records) {
                if (record.location & 3) continue;
                for (unsigned i = 0; i < record.known; ++i) {
                    const auto [offset, value] = pairs.at(record.first + i);
                    result.add(offset, value);
                }
            }
        };
        merge(public_records);
        merge(internal_records);
        return result;
    }();
    static constexpr auto v7 = [] {
        State result;
        for (auto bank : {services::agc7::public_banks[0], services::agc7::internal_banks[0]})
            for (auto [offset, value] : bank.regs) result.add(offset, value);
        return result;
    }();
    constexpr uint32_t invalid = 0x80890001u;
    const uint32_t first = r.rsi, last = r.rdx, instance = r.rcx;
    if (first >= last) return 0;
    if (instance >= versions.size()) return invalid;
    const auto version = versions[instance];
    if (!version) return 0;
    if (!r.rdi || (version != 7 && version != 13)) return invalid;
    const auto& state = version == 7 ? v7 : v13;
    // Emit one final zero when the descriptor runs out. Leave the tail alone.
    const auto start = std::min(first, state.last + 1);
    const size_t bytes = 4 * std::min(last - first, state.last + 2 - start);
    const auto data = reinterpret_cast<const uint8_t*>(state.words.data() + start);
    return r.rdi <= UINT64_MAX - bytes && memory.write(r.rdi, {data, bytes}) == cpu::CopyResult::ok
        ? 0 : invalid;
}

// AnyPS5 7251c7a8, Command/src/Memset.cpp. Lower whole 16-byte blocks
// to a single ordered WRITE_DATA instead of issuing a private compute
// shader. Snapshot the pattern now, defer all destination writes to submit.
inline uint64_t live_memset_exclusive(cpu::Engine& engine, const cpu::Registers& r, ScopedStackBounds stack) {
    constexpr uint64_t limit = 1ull << 48;
    std::array<uint32_t, 4> pattern;
    if (!r.rsi || r.rsi % 4 || !r.rcx || r.rcx % 16 || r.rcx > 0x3ffc * 4 ||
        r.rsi > limit - r.rcx || !engine.gpu_writable(r.rsi, r.rcx) ||
        !r.rdx || r.rdx > limit - sizeof(pattern) ||
        engine.memory().read(r.rdx, {reinterpret_cast<uint8_t*>(pattern.data()), sizeof(pattern)}) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_memset_exclusive");
    const auto count = uint32_t(r.rcx / 4);
    std::vector<uint32_t> words{0xc0003700u | ((count + 2) << 16), 0x100200u,
                                uint32_t(r.rsi), uint32_t(r.rsi >> 32)};
    words.resize(count + 4);
    for (size_t i = 4; i < words.size(); i += 4)
        std::copy(pattern.begin(), pattern.end(), words.begin() + i);
    return scoped_append(engine, r, words, stack);
}

// Dynamic registrations are separate from the pinned startup shader
// sequence. Both halves must still occupy GPU-visible session mappings.
class LiveShaderHalves {
    services::ScopedShader shaders;
    // Between the defaults tables and the direct-memory arena. Map only
    // committed GS results. Hull fusion needs no new program storage.
    uint64_t next = 0x51800000;
public:
    uint32_t create(cpu::Engine& engine, const cpu::Registers& r) {
        std::array<uint8_t, 1> type{};
        if (!r.rsi || r.rsi > UINT64_MAX - 91 ||
            engine.memory().read(r.rsi + 90, type) != cpu::CopyResult::ok || type[0] < 4 || type[0] > 7)
            throw std::runtime_error("invalid_agc_shader_half");
        return shaders.create(engine.memory(), r.rdi, r.rsi, r.rdx,
            [&](uint64_t at, size_t bytes, bool) { return engine.gpu_readable(at, bytes); });
    }

    uint32_t fuse(cpu::Engine& engine, const cpu::Registers& r) {
        uint64_t pending{};
        auto allocate = [&](uint64_t bytes) -> uint64_t {
            const auto length = (bytes + 0x3fff) & ~uint64_t{0x3fff};
            if (length > 0x52000000 - next) return 0;
            engine.map(next, length, 6);
            try {
                engine.protect_gpu_readonly(next, length);
            } catch (...) {
                engine.unmap_data(next, length);
                throw;
            }
            pending = length;
            return next;
        };
        auto release = [&](uint64_t at, size_t) {
            engine.unmap_data(at, pending);
            pending = 0;
        };
        auto owned = [&](uint64_t at, size_t bytes, bool) { return engine.gpu_readable(at, bytes); };
        const auto status = services::fuse_shader(engine.memory(), r, shaders, owned, allocate, release);
        if (!status) next += pending;
        return status;
    }
};
}
