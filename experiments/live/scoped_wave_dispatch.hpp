#pragma once
#include "scoped_wave.hpp"
#include "scoped_wave_memory.hpp"
#include "scoped_compute.hpp"

namespace ps5::runtime::live_profile {

// The paired program registers were verified by capture_scoped_state.
// Preserve the entry within the complete code allocation, not just the
// short prefix used by the specialized broadcast/store decoders.
struct ScopedWaveProgram {
    uint32_t lo{}, hi{};
    std::optional<uint32_t> resource1;

    void observe(uint32_t reg, uint32_t value) {
        if (reg == 0x20c) lo = value;
        if (reg == 0x20d) hi = value;
        if (reg == 0x212) resource1 = value;
    }

    std::vector<uint32_t> code(const gpu::SubmissionCapture& capture) const {
        const auto entry = (uint64_t(hi & 255) << 40) | (uint64_t(lo) << 8);
        for (const auto& r : capture.resources) {
            if (entry < r.address || entry - r.address >= r.bytes.size()) continue;
            const auto bytes = std::span(r.bytes).subspan(entry - r.address);
            if (bytes.size() % 4 || bytes.size() > 65536)
                throw std::runtime_error("invalid_scoped_wave_code");
            std::vector<uint32_t> words(bytes.size() / 4);
            std::memcpy(words.data(), bytes.data(), bytes.size());
            return words;
        }
        throw std::runtime_error("missing_scoped_wave_program");
    }
};

// One derived entry per live session. No guest pointers, persistent state
// or unverified execution keys. Restore always starts with a cold cache.
class ScopedWaveCache {
    friend void stage_chain_dispatch(const gpu::SubmissionCapture&, const ScopedDispatchState&,
                                     const ScopedWaveProgram&, ScopedWriteSet&, ScopedWaveCache*);
    struct Key {
        uint32_t lo, hi, resource1, resource2;
        std::array<uint32_t,3> threads, groups;
        uint64_t fp_control;
        std::vector<uint32_t> code;
        bool operator==(const Key&) const = default;
    };
    struct Entry { Key key; std::array<uint32_t,16> user; ScopedWaveMemory::Snapshot snapshot; };
    std::optional<Entry> saved;
    uint64_t reused{}, cold{}, key_misses{}, user_misses{}, input_misses{}, user_changed_hits{};
    std::array<uint64_t,16> sgpr_misses{};
public:
    uint64_t hits() const { return reused; }
    ~ScopedWaveCache() {
        const auto* flag = std::getenv("PS5_TRACE_GPU_FAILURE");
        if (flag && std::string_view(flag) == "1") {
            std::fprintf(stderr,"GPU_WAVE_CACHE hits=%llu cold=%llu key_misses=%llu user_misses=%llu input_misses=%llu user_changed_hits=%llu sgpr_misses=",
                static_cast<unsigned long long>(reused), static_cast<unsigned long long>(cold),
                static_cast<unsigned long long>(key_misses), static_cast<unsigned long long>(user_misses),
                static_cast<unsigned long long>(input_misses),
                static_cast<unsigned long long>(user_changed_hits));
            for (unsigned n = 0; n < sgpr_misses.size(); ++n)
                std::fprintf(stderr,"%s%llu",n ? "," : "",static_cast<unsigned long long>(sgpr_misses[n]));
            std::fputc('\n',stderr);
        }
    }
};

inline void stage_chain_dispatch(const gpu::SubmissionCapture& capture,
        const ScopedDispatchState& state, const ScopedWaveProgram& program, ScopedWriteSet& writes,
        ScopedWaveCache* cache = nullptr) {
    if (decode_scoped_image_store(state.code) || decode_scoped_extra(state.code) != ScopedExtraKernel::unknown) {
        stage_scoped_compute(capture, state, writes);
        return;
    }
    uint64_t fp_control = 0;
#if defined(__aarch64__)
    if (cache) asm volatile("mrs %0, fpcr" : "=r"(fp_control));
#elif defined(__x86_64__)
    if (cache) fp_control = __builtin_ia32_stmxcsr() & ~63u;
#else
    cache = nullptr;
#endif
    ScopedWaveMemory memory(writes);
    try {
        const auto words = std::span(capture.commands.words);
        if (state.offset > words.size() || words.size() - state.offset < 5)
            throw std::runtime_error("invalid_scoped_wave_dispatch");
        const auto p = words.subspan(state.offset, 5);
        // One Wave64 per group. Pack enabled group IDs directly after user
        // data, no scratch, LDS, extra ABI fields or partial local groups.
        const auto count = (state.resource2 >> 1) & 31u;
        const auto components = 1 + ((state.resource2 >> 11) & 3u);
        const auto ids = state.resource2 & 0x380u;
        if (p[0] != 0xc0031500 || (p[4] != 0x41 && p[4] != 0x61) || !program.resource1 ||
            (ids != 0x80 && ids != 0x380) ||
            (*program.resource1 & 0x33000u) || components > 3 ||
            state.resource2 != ((count << 1) | ids | ((components-1) << 11)) ||
            count > state.user.size() ||
            !std::all_of(state.present.begin(), state.present.begin()+count, [](bool present) { return present; }))
            throw std::runtime_error("unsupported_scoped_wave_abi");
        // AnyPS5 Dispatch.cpp:241. Thread dimensions can only be reduced
        // to complete groups here. Partial waves require a different mask.
        std::array<uint32_t,3> grid{p[1],p[2],p[3]};
        size_t groups = 1, lanes = 1;
        for (unsigned i = 0; i < 3; ++i) {
            if (!state.threads[i] || state.threads[i] > 64 / lanes)
                throw std::runtime_error("invalid_scoped_wave_grid");
            if (p[4] == 0x61) {
                if (grid[i] % state.threads[i]) throw std::runtime_error("invalid_scoped_wave_grid");
                grid[i] /= state.threads[i];
            }
            if (!grid[i] || grid[i] > 4096 / groups)
                throw std::runtime_error("invalid_scoped_wave_grid");
            groups *= grid[i];
            lanes *= state.threads[i];
        }
        if (lanes != 64) throw std::runtime_error("invalid_scoped_wave_grid");
        auto code = program.code(capture);
        if (!std::equal(code.begin(), code.begin() + std::min(code.size(), state.code.size()), state.code.begin()))
            throw std::runtime_error("invalid_scoped_wave_code");
        ScopedWaveCache::Key key{program.lo,program.hi,*program.resource1,state.resource2,
            state.threads,grid,fp_control,std::move(code)};
        std::array<uint32_t,16> user{};
        std::copy_n(state.user.begin(),count,user.begin());
        if (cache) {
            if (!cache->saved) ++cache->cold;
            else if (cache->saved->key != key) ++cache->key_misses;
            else {
                const auto& old = *cache->saved;
                const auto required = old.snapshot.required_user();
                bool changed = false;
                for (unsigned n = 0; n < count; ++n) {
                    if (!(required & (1u << n)) || old.user[n] == user[n]) continue;
                    ++cache->sgpr_misses[n];
                    changed = true;
                }
                if (changed) ++cache->user_misses;
                else if (!memory.replay(old.snapshot,user)) ++cache->input_misses;
                else {
                    ++cache->reused;
                    cache->user_changed_hits += old.user != user;
                    return;
                }
            }
            memory.begin_recording();
        }
        const ScopedWave wave(key.code);
        if (!wave.size() || wave.size() > (2u << 20) / groups)
            throw std::runtime_error("scoped_wave_budget");
        auto scalar = [&](uint64_t at, std::span<uint32_t> out) { memory.scalar(at, out); };
        auto image = [&](bool store, std::span<const uint32_t,8> descriptor, std::span<const uint32_t> coords,
                         uint32_t mask, std::span<uint32_t> data) {
            memory.image(store, descriptor, coords, mask, data);
        };
        auto buffer = [&](auto descriptor, uint32_t index, const auto& data) {
            memory.store_buffer(descriptor,index,data);
        };
        const unsigned group_ids = ids == 0x80 ? 1 : 3;
        std::array<uint32_t,19> initial{};
        std::copy_n(state.user.begin(), count, initial.begin());
        for (uint32_t z = 0; z < grid[2]; ++z)
            for (uint32_t y = 0; y < grid[1]; ++y)
                for (uint32_t x = 0; x < grid[0]; ++x) {
                    initial[count] = x;
                    initial[count+1] = y;
                    initial[count+2] = z;
                    wave.run(std::span(initial).first(count + group_ids), state.threads, components,
                             scalar, image, memory.provenance(), group_ids, buffer);
                }
        memory.stage();
        // The image replay snapshot does not describe buffer writes.
        if (cache && !memory.has_buffer()) cache->saved.emplace(std::move(key),user,std::move(memory).save());
    } catch (...) {
        memory.diagnose(capture.sequence);
        throw;
    }
}
}
