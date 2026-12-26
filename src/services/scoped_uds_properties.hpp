#pragma once

#include "services/uds_events.hpp"
#include <algorithm>
#include <map>
#include <string>

namespace ps5::services {
// ps5rs 6122a08e and AnyPS5 7251c7a8 libSceNpUniversalDataSystem/src/
// EventProperty{Array,Object}.cpp, Context.cpp, Handle.cpp and System.cpp.
inline constexpr std::array<std::string_view, 16> scoped_uds_nids{
    "Hm7qubT3b70", "s6W4Zl4Slgk", "wB7IWzGp2v0", "AUIHb7jUX3I", "47UAEuQl+iI",
    "rdi9BAfDLq8", "0+l4QSWCM4E", "JmgwKm96Lq4", "XY14n3jNIpE",
    "Fidd8vWgyVE", "lbPlT4+QVcE", "4Fu8tHW+u-k", "56QLTqx911s",
    "74ASEqxSnkM", "AzD4irAcKE4", "xvsP5Yz6FmY"
};

// Offline UDS discards values at the boundary. Retain the observable handle
// graph, including invalidation of descendants when a key is replaced.
class ScopedUdsProperties {
    struct Node {
        uint64_t parent{};
        std::string key;
        bool array{};
    };
    std::map<uint64_t, Node> nodes;
    uint64_t next = 1; // Odd tokens never overlap aligned OfflineUdsEvents tokens.
    static constexpr uint32_t invalid = uint32_t(-2141900542);
    static constexpr uint32_t bad_key = uint32_t(-2141900524);
    static constexpr uint32_t bad_object = uint32_t(-2141900519);
    static constexpr uint32_t bad_array = uint32_t(-2141900518);

    bool live(uint64_t token, bool array, uint64_t root) const {
        if (token && token == root) return !array;
        auto it = nodes.find(token);
        return it != nodes.end() && it->second.array == array;
    }
    void discard(uint64_t parent, std::string_view key, uint64_t keep = 0) {
        // Parents are always older than their children. A single ascending
        // sweep also removes descendants of any erased odd token.
        for (auto it = nodes.begin(); it != nodes.end();) {
            const auto& n = it->second;
            if ((it->first != keep && n.parent == parent && (key.empty() || n.key == key)) || ((n.parent & 1) && !nodes.contains(n.parent)))
                it = nodes.erase(it);
            else ++it;
        }
    }
    // Event.cpp bounds guest names to 0x1000. Apply the same offline
    // budget to discarded strings before invalidating any child handles.
    static bool readable_string(cpu::GuestMemory& mem, uint64_t at, bool allow_empty) {
        if (!at) return false;
        for (size_t i = 0; i < 4096 && i <= UINT64_MAX - at; ++i) {
            uint8_t ch{};
            if (mem.read(at + i, {&ch, 1}) != cpu::CopyResult::ok) return false;
            if (!ch) return allow_empty || i != 0;
        }
        return false;
    }
    static bool read_key(cpu::GuestMemory& mem, uint64_t at, std::string& key) {
        if (!at) return false;
        for (size_t i = 0; i < 256 && i <= UINT64_MAX - at; ++i) {
            uint8_t ch{};
            if (mem.read(at + i, {&ch, 1}) != cpu::CopyResult::ok) return false;
            if (!ch) return !key.empty();
            key.push_back(char(ch));
        }
        return false;
    }
    uint32_t issue(cpu::GuestMemory& mem, uint64_t output, Node node) {
        if (output) {
            if (nodes.size() >= 1024 || next >= UINT64_MAX - 1 || output > UINT64_MAX - 7) return invalid;
            const auto bytes = std::bit_cast<std::array<uint8_t, 8>>(next);
            nodes.emplace(next, node);
            if (mem.write(output, bytes) != cpu::CopyResult::ok) {
                nodes.erase(next);
                return invalid;
            }
            next += 2;
        }
        if (!node.key.empty()) discard(node.parent, node.key, output ? next - 2 : 0);
        return 0;
    }
public:
    template<class A> void checkpoint(A& ar) { ar(nodes, next); }
    void terminate_session(Uds& uds, OfflineUdsEvents& events) {
        nodes.clear();
        events.retire();
        uds = Uds{};
    }

    uint32_t call(Uds& uds, OfflineUdsEvents& events, std::string_view nid,
                  cpu::GuestMemory& mem, const cpu::Registers& r) {
        const auto& [create_array, create_object, destroy_context, destroy_handle, terminate,
            aa, ab, af, ao, ob, of, od, oi, oo, ou, ou64] = scoped_uds_nids;
        if (nid == terminate) {
            terminate_session(uds, events);
            return 0;
        }
        if (nid == destroy_context || nid == destroy_handle) {
            uds.release(nid == destroy_context, uint32_t(r.rdi));
            return 0;
        }
        const auto root = events.properties();
        for (auto [id, op] : uds_events) {
            if (id != nid || (op != UdsOp::stats && op != UdsOp::create &&
                             op != UdsOp::post && op != UdsOp::destroy)) continue;
            if (op == UdsOp::create && uds.initialized() && !readable_string(mem, r.rdi, false))
                return uint32_t(-2141900531); // INVALID_EVENT_NAME
            auto status = events.call(uds, mem, op, r);
            if (!status && op == UdsOp::destroy) discard(root, {});
            return status;
        }
        if (!uds.initialized()) return uint32_t(-2141900521);
        if (nid == create_array || nid == create_object)
            return r.rdi ? issue(mem, r.rdi, {0, {}, nid == create_array}) : invalid;
        const bool array = nid == aa || nid == ab || nid == af || nid == ao || nid == uds_events[6].nid;
        const bool object = nid == ob || nid == of || nid == od || nid == oi || nid == oo ||
            nid == ou || nid == ou64 || nid == uds_events[2].nid ||
            nid == uds_events[5].nid || nid == uds_events[7].nid;
        if (!array && !object) throw std::runtime_error("unsupported_scoped_service");
        if (!live(r.rdi, array, root)) return array ? bad_array : bad_object;
        std::string key;
        if (object && !read_key(mem, r.rsi, key)) return bad_key;
        const bool child_array = nid == aa || nid == uds_events[5].nid;
        const auto value = array ? r.rsi : r.rdx;
        if (child_array || nid == ao || nid == oo) {
            if (value && !live(value, child_array, root)) return child_array ? bad_array : bad_object;
            return issue(mem, array ? r.rdx : r.rcx, {r.rdi, std::move(key), child_array});
        }
        if (nid == uds_events[6].nid || nid == uds_events[7].nid) {
            if (!value) return uint32_t(-2141900523);
            if (!readable_string(mem, value, true)) return invalid;
        }
        if (object) discard(r.rdi, key);
        return 0;
    }
};
}
