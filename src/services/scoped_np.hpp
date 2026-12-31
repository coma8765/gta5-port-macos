#pragma once
#include "ps5/cpu.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <string_view>

namespace ps5::services {
// AnyPS5 7251c7a8 ModuleTable.hpp and libSceNpCppWebApi/Export.cpp:1514.
// CppWebApi, NpUtility, Json2 and NpAuth are offline startup stubs only.
inline constexpr std::array<uint64_t, 4> scoped_np_modules{0x115, 0x19, 0xe7, 0x9d};
inline constexpr std::array<std::string_view, 5> scoped_np_nids{
    "8x++mBOUeso", "52AlYvq+dmk", "Y295ygEccqk", "UYPxv8MIzGo", "oTirsxQpqj0"
};

class ScopedNp {
    static constexpr uint64_t web = 0x115, json = 0xe7;
    // Keep only direct loads in checkpoints. CppWebApi imports Json2, so
    // its dependency remains resident until the last web reference goes away.
    std::array<uint32_t, 4> loads{};
    std::map<uint64_t, uint64_t> contexts;
    uint64_t next = 1;
    static constexpr uint32_t invalid = 0x80553503, exhausted = 0x80553504;
public:
    template<class A> void checkpoint(A& ar) { ar(loads, contexts, next); }

    static bool supports(uint64_t id) { return std::ranges::count(scoped_np_modules, id); }
    uint32_t count(uint64_t id) const {
        const auto it = std::ranges::find(scoped_np_modules, id);
        if (it == scoped_np_modules.end()) throw std::runtime_error("unsupported_sysmodule_id");
        return loads[it - scoped_np_modules.begin()];
    }
    bool loaded(uint64_t id) const { return count(id) || (id == json && count(web)); }
    uint32_t unload(uint64_t id, bool has_json_values = false) {
        if (!count(id)) return 0x805a1001;
        const bool releases_json = (id == json && !count(web)) || (id == web && !count(json));
        if (count(id) == 1 && ((id == web && !contexts.empty()) || (releases_json && has_json_values)))
            throw std::runtime_error("scoped_np_module_in_use");
        --loads[std::ranges::find(scoped_np_modules, id) - scoped_np_modules.begin()];
        return 0;
    }
    bool json_loaded() const { return loaded(json); }
    uint32_t load(uint64_t id) {
        const auto it = std::ranges::find(scoped_np_modules, id);
        if (it == scoped_np_modules.end()) throw std::runtime_error("unsupported_sysmodule_id");
        auto& n = loads[it - scoped_np_modules.begin()];
        if (n == UINT32_MAX) throw std::runtime_error("sysmodule_load_limit");
        ++n;
        return 0;
    }
    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        if (!loads[0]) throw std::runtime_error("np_web_not_loaded");
        const auto& [params, destroy, context, init, term] = scoped_np_nids;
        if (nid == destroy) return 0;
        auto store = [&](uint64_t at, uint64_t token) {
            return at && at <= UINT64_MAX - 7 &&
                memory.write(at, std::bit_cast<std::array<uint8_t, 8>>(token)) == cpu::CopyResult::ok;
        };
        if (nid == context) {
            // Reconstructing a live context would destroy its guest token
            // while leaving the session unable to terminate or unload it.
            if (contexts.contains(r.rdi)) throw std::runtime_error("np_web_live_context_reconstruction");
            return store(r.rdi, 0) ? 0 : invalid;
        }
        if (nid == term) {
            auto it = contexts.find(r.rdi);
            std::array<uint8_t, 8> data{};
            if (it == contexts.end() || memory.read(r.rdi, data) != cpu::CopyResult::ok ||
                std::bit_cast<uint64_t>(data) != it->second) return 0x80553502;
            if (!store(r.rdi, 0)) return invalid;
            contexts.erase(it);
            return 0;
        }
        if (nid != params && nid != init) throw std::runtime_error("unsupported_np_web_call");
        std::array<uint8_t, 36> bytes{};
        if (!r.rdi || r.rdi > UINT64_MAX - 35 || memory.read(r.rdi, bytes) != cpu::CopyResult::ok)
            return invalid;
        if (nid == params) {
            std::fill_n(bytes.begin(), 16, 0);
            const int32_t priority = 700, arena = 0x80000;
            const uint64_t storage = 0x8000;
            std::memcpy(bytes.data()+16, &priority, 4);
            std::memcpy(bytes.data()+24, &storage, 8);
            std::memcpy(bytes.data()+32, &arena, 4);
            return memory.write(r.rdi, bytes) == cpu::CopyResult::ok ? 0 : invalid;
        }
        uint64_t mode;
        int32_t size;
        std::memcpy(&mode, bytes.data(), 8);
        std::memcpy(&size, bytes.data()+32, 4);
        if (!r.rsi) return invalid;
        if (contexts.contains(r.rsi)) return 0x80553511;
        if (mode > 1) return 0x80553519;
        if (size <= 0 || contexts.size() >= 32) return exhausted;
        // A session token stands in for the host arena. No remote operations.
        const auto token = 0x4e50000000000000ULL | next;
        if (!store(r.rsi, token)) return invalid;
        contexts.emplace(r.rsi, token);
        ++next;
        return 0;
    }
};
}
