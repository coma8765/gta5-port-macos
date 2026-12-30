#pragma once

#include "ps5/cpu.hpp"
#include "services/batch9_ajm.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <map>
#include <set>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/libSceAjm.txt
inline constexpr std::array<std::string_view, 8> scoped_ajm_nids{
    "dl+4eHSzUu4", "MHur6qCsUus", "Q3dyFuwGn64", "Wi7DtlLV+KI",
    "MmpF1XsQiHw", "bkRHEYG6lEM", "pIpGiaYkHkM", "uSrXaxT+oPQ"};

// AnyPS5 7251c7a8 core/libs/prx/libSceAjm.native/src/Ajm.cpp:42,219,2355-2384.
// Only context, registration and batch descriptor setup. No decoder,
// instance, batch execution or job completion is exposed by this muted endpoint.
class ScopedAjm {
    static constexpr uint32_t invalid_parameter = 0x80930005u;
    static constexpr uint32_t bad_context = 0x80930002u, exhausted = 0x80930007u;
    // Bounded offline bookkeeping. Registration does not install a decoder.
    static constexpr size_t context_limit = 64, module_limit = 256;
    std::map<uint32_t, std::set<uint32_t>> active;
    uint32_t next_context = 1;

public:
    bool valid_context(uint32_t id) const { return active.contains(id); }
    template<class A> void checkpoint(A& ar) {
        ar(next_context, active);
        if (active.size() > context_limit) throw std::runtime_error("invalid_ajm_checkpoint");
        for (const auto& [id, modules] : active)
            if (!id || (next_context && id >= next_context) || modules.size() > module_limit)
                throw std::runtime_error("invalid_ajm_checkpoint");
    }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& [initialize, finalize, register_module, unregister_module,
                     batch_init, register_memory, unregister_memory, codec_info] = scoped_ajm_nids;
        if (nid == initialize) {
            // The first argument is ignored. A failed copyout consumes no ID.
            if (!r.rsi || r.rsi > UINT64_MAX - 3) return invalid_parameter;
            if (!next_context) throw std::runtime_error("scoped_ajm_context_exhausted");
            if (active.size() == context_limit) return exhausted;
            static_assert(std::endian::native == std::endian::little);
            const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(next_context);
            const auto slot = active.try_emplace(next_context).first;
            if (memory.write(r.rsi, bytes) != cpu::CopyResult::ok) {
                active.erase(slot);
                return invalid_parameter;
            }
            ++next_context;
            return 0;
        }
        // Ajm.cpp:2386-2397,2471-2480. Memory registration has no host
        // mapping effect. Batch initialization writes only AjmBatchInfo.
        if (nid == register_memory || nid == unregister_memory) return 0;
        if (nid == batch_init) {
            if (!r.rdi || !r.rdx || r.rdx > UINT64_MAX - 23) return invalid_parameter;
            const std::array<uint64_t, 3> info{r.rdi, 0, r.rsi};
            const auto bytes = std::bit_cast<std::array<uint8_t, 24>>(info);
            return memory.write(r.rdx, bytes) == cpu::CopyResult::ok ? 0 : invalid_parameter;
        }
        if (nid == codec_info) {
            std::array<uint8_t, 24> bytes{};
            if (!r.rdi || r.rdi > UINT64_MAX - 23 || memory.read(r.rdi, bytes) != cpu::CopyResult::ok)
                return invalid_parameter;
            const auto info = std::bit_cast<std::array<uint64_t, 3>>(bytes);
            if (!info[0]) return invalid_parameter;
            return ajm9::append(ajm9::Job::codec_info, memory, r, info);
        }
        const auto id = uint32_t(r.rdi);
        if (nid == finalize) {
            // Finalize is idempotent for issued IDs. Retire the context
            // so extended job APIs cannot subsequently use a stale ID.
            if (!id || (next_context && id >= next_context)) return bad_context;
            active.erase(id);
            return 0;
        }
        if (nid == register_module || nid == unregister_module) {
            if (nid == register_module && r.rdx) return invalid_parameter;
            auto it = active.find(id);
            if (it == active.end()) return bad_context;
            auto& modules = it->second;
            const auto codec = uint32_t(r.rsi);
            if (nid == unregister_module) modules.erase(codec);
            else {
                if (modules.size() == module_limit && !modules.contains(codec)) return exhausted;
                modules.insert(codec);
            }
            return 0;
        }
        throw std::runtime_error("unsupported_scoped_ajm");
    }
};
}
