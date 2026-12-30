#pragma once

#include "services/scoped_system_extra.hpp"
#include "services/uds_events.hpp"
#include <algorithm>
#include <charconv>
#include <string>
#include <vector>

namespace ps5::services {
// ps5rs 6122a08e and AnyPS5 7251c7a8 libSceNpUniversalDataSystem/src/
// EventProperty{Array,Object}.cpp, Event.cpp and UdsEvent.cpp.
inline constexpr std::array<std::string_view, 16> scoped_uds_nids{
    "Hm7qubT3b70", "s6W4Zl4Slgk", "wB7IWzGp2v0", "AUIHb7jUX3I", "47UAEuQl+iI",
    "rdi9BAfDLq8", "0+l4QSWCM4E", "JmgwKm96Lq4", "XY14n3jNIpE",
    "Fidd8vWgyVE", "lbPlT4+QVcE", "4Fu8tHW+u-k", "56QLTqx911s",
    "74ASEqxSnkM", "AzD4irAcKE4", "xvsP5Yz6FmY"
};
inline constexpr std::array<std::string_view, 11> scoped_plugin_uds_nids{
    "+s14jq-KGYw", "vj6CQGWtEBg", "kKUH0Viib3c", "W-0xwY0ZMjw", "wAcxBDLHj1M",
    "BypQuF113-k", "viVXAwmmYrY", "Qo9qR7v5zO4", "yMi0xAOpmXM", "sbSYZLR5AiE", "IEdUCV9j2Cw"
};

// Only EventToString and EventEstimateSize observe values offline. Keep the
// tagged text and packed length of each scalar, never guest pointers.
class ScopedUdsProperties {
    enum class Kind { object, array, scalar };
    struct Node {
        Kind kind{};
        uint64_t token{};
        std::string key, text;
        size_t bytes{};
        std::vector<Node> children;

        Node* find(uint64_t id) {
            if (token == id) return this;
            for (auto& child : children)
                if (auto* hit = child.find(id)) return hit;
            return nullptr;
        }
        void clear_handles() {
            token = 0;
            for (auto& child : children) child.clear_handles();
        }
    };
    std::vector<Node> roots;
    uint64_t next = 1; // Only odd tokens. OfflineUdsEvents owns aligned event roots.
    static constexpr uint32_t invalid = uint32_t(-2141900542), bad_key = uint32_t(-2141900524),
        bad_value = uint32_t(-2141900523), bad_event = uint32_t(-2141900522),
        bad_object = uint32_t(-2141900519), bad_array = uint32_t(-2141900518);

    Node* lookup(uint64_t id, Kind kind) {
        if (id)
            for (auto& root : roots)
                if (auto* n = root.find(id)) return n->kind == kind ? n : nullptr;
        return nullptr;
    }
    void release(uint64_t id, Kind kind) {
        std::erase_if(roots, [&](const auto& root) { return root.token == id && root.kind == kind; });
    }
    static bool read_string(cpu::GuestMemory& mem, uint64_t at, std::string& text, size_t limit = 4096) {
        for (size_t i = 0; at && i < limit && i <= UINT64_MAX - at; ++i) {
            uint8_t ch{};
            if (!scoped_io::get(mem, at + i, ch)) return false;
            if (!ch) return true;
            text.push_back(char(ch));
        }
        return false;
    }
    // Validate the prospective tree before replacing a child or publishing an
    // output. Bound both cloned data and recursion, independently of pool hints.
    bool fits(const Node& added, const Node* parent = nullptr, const Node* replaced = nullptr) const {
        size_t count = 0, bytes = 0;
        auto visit = [&](auto& self, const Node& n, unsigned depth) -> bool {
            if (&n == replaced) return true;
            bytes += n.text.size() + n.key.size();
            if (++count > 1024 || bytes > 1024 * 1024 || depth > 32) return false;
            for (auto& child : n.children)
                if (!self(self, child, depth + 1)) return false;
            return &n != parent || self(self, added, depth + 1);
        };
        for (auto& root : roots)
            if (!visit(visit, root, 0)) return false;
        return parent || visit(visit, added, 0);
    }
    uint32_t insert(cpu::GuestMemory& mem, uint64_t output, Node node, Node* parent = nullptr) {
        auto& list = parent ? parent->children : roots;
        Node* old = nullptr;
        if (parent && parent->kind == Kind::object)
            for (auto& n : list)
                if (n.key == node.key) { old = &n; break; }
        if (!fits(node, parent, old)) return invalid;
        if (output) {
            if (next >= UINT64_MAX - 1 || !scoped_io::put(mem, output, next)) return invalid;
            node.token = next;
            next += 2;
        }
        if (old) *old = std::move(node);
        else list.push_back(std::move(node));
        return 0;
    }

    static size_t packed_string(size_t length, bool binary = false) {
        return length + ((!binary && length < 32) ? 1 : length < 256 ? 2 : length < 65536 ? 3 : 5);
    }
    static size_t packed_size(const Node& n) {
        if (n.kind == Kind::scalar) return n.bytes;
        size_t size = n.children.size() < 16 ? 1 : 3;
        for (const auto& child : n.children) {
            if (n.kind == Kind::object) size += packed_string(child.key.size());
            size += packed_size(child);
        }
        return size;
    }
    static void format(const Node& n, std::string& text, size_t indent) {
        if (n.kind == Kind::scalar) { text += n.text; return; }
        const bool object = n.kind == Kind::object;
        text += object ? "{\n" : "[\n";
        for (const auto& child : n.children) {
            text.append(indent + 4, ' ');
            if (object) text += "\"" + child.key + "\": ";
            format(child, text, indent + 4);
            text += ",\n";
        }
        text.append(indent, ' ');
        text += object ? '}' : ']';
    }
    uint32_t describe(bool estimate, uint64_t root, cpu::GuestMemory& mem, const cpu::Registers& r) {
        auto* n = lookup(root, Kind::object);
        if (!n || r.rdi != root - 8) return bad_event;
        // The two map keys are "eventName" and "properties".
        if (estimate) {
            const uint64_t bytes = 1 + packed_string(9) + packed_string(n->key.size()) +
                                   packed_string(10) + packed_size(*n);
            return scoped_io::put(mem, r.rsi, bytes) ? 0 : invalid;
        }
        if ((!r.rsi && !r.rcx) || (r.rcx && !scoped_io::writable<uint64_t>(mem, r.rcx))) return invalid;
        std::string text = "{\n    \"eventName\": \"" + n->key + "\",\n    \"properties\": ";
        format(*n, text, 4);
        text += ",\n}";
        const uint64_t length = text.size();
        if (r.rsi && r.rdx) {
            const size_t copied = std::min(length, r.rdx - 1);
            text.resize(copied);
            if (r.rsi > UINT64_MAX - copied ||
                mem.write(r.rsi, {reinterpret_cast<const uint8_t*>(text.c_str()), copied + 1}) != cpu::CopyResult::ok)
                return invalid;
        }
        return !r.rcx || scoped_io::put(mem, r.rcx, length) ? 0 : invalid;
    }
    static bool clone(Node& node, const Node* source) {
        if (!source) return false;
        node.children = source->children;
        node.clear_handles();
        return true;
    }

public:
    static double real_arg(std::string_view nid, cpu::Engine& engine, unsigned thread) {
        if (nid == scoped_uds_nids[7] || nid == scoped_uds_nids[10]) return engine.scalar_args(thread)[0];
        if (nid == scoped_uds_nids[11] || nid == scoped_plugin_uds_nids[9]) return engine.double_arg(thread);
        return 0;
    }
    template<class A> void checkpoint(A& ar) { ar(roots, next); }
    void terminate_session(Uds& uds, OfflineUdsEvents& events) {
        roots.clear();
        events.retire();
        uds = Uds{};
    }

    uint32_t call(Uds& uds, OfflineUdsEvents& events, std::string_view nid,
                  cpu::GuestMemory& mem, const cpu::Registers& r, double real = 0) {
        const auto& [create_array, create_object, destroy_context, destroy_handle, terminate,
            aa, ab, af, ao, ob, of, od, oi64, oo, ou, ou64] = scoped_uds_nids;
        const auto& [estimate, to_string, destroy_object, destroy_array, obin, ai, ai64, au64, au, ad, abin]
            = scoped_plugin_uds_nids;
        if (nid == terminate) {
            terminate_session(uds, events);
            return 0;
        }
        if (nid == destroy_context || nid == destroy_handle) {
            uds.release(nid == destroy_context, uint32_t(r.rdi));
            return 0;
        }
        if (nid == uds_events[0].nid) return events.call(uds, mem, UdsOp::stats, r);
        if (!uds.initialized()) return uint32_t(-2141900521);
        const auto root = events.properties();
        if (nid == uds_events[1].nid) {
            Node node;
            if (!read_string(mem, r.rdi, node.key) || node.key.empty()) return uint32_t(-2141900531);
            if (r.rsi && !clone(node, lookup(r.rsi, Kind::object))) return bad_object;
            if (!fits(node)) return invalid;
            auto args = r;
            args.rsi = 0; // The property snapshot is owned by this layer.
            if (auto status = events.call(uds, mem, UdsOp::create, args)) return status;
            node.token = events.properties();
            roots.push_back(std::move(node));
            return 0;
        }
        if (nid == uds_events[3].nid) return events.call(uds, mem, UdsOp::post, r);
        if (nid == uds_events[4].nid) {
            if (auto status = events.call(uds, mem, UdsOp::destroy, r)) return status;
            release(root, Kind::object);
            return 0;
        }
        if (nid == estimate || nid == to_string) return describe(nid == estimate, root, mem, r);
        if (nid == destroy_object || nid == destroy_array) {
            if (r.rdi & 1) release(r.rdi, nid == destroy_array ? Kind::array : Kind::object);
            return 0;
        }
        Node node;
        if (nid == create_array || nid == create_object) {
            node.kind = nid == create_array ? Kind::array : Kind::object;
            return r.rdi ? insert(mem, r.rdi, std::move(node)) : invalid;
        }
        const bool array = nid == aa || nid == ab || nid == af || nid == ao || nid == uds_events[6].nid ||
            nid == ai || nid == ai64 || nid == au || nid == au64 || nid == ad || nid == abin;
        const bool object = nid == ob || nid == of || nid == od || nid == oi64 || nid == oo || nid == obin ||
            nid == ou || nid == ou64 || nid == uds_events[2].nid ||
            nid == uds_events[5].nid || nid == uds_events[7].nid;
        if (!array && !object) throw std::runtime_error("unsupported_scoped_service");
        auto* parent = lookup(r.rdi, array ? Kind::array : Kind::object);
        if (!parent) return array ? bad_array : bad_object;
        if (object && (!read_string(mem, r.rsi, node.key, 256) || node.key.empty())) return bad_key;
        const bool child_array = nid == aa || nid == uds_events[5].nid;
        const auto value = array ? r.rsi : r.rdx, extra = array ? r.rdx : r.rcx;
        if (child_array || nid == ao || nid == oo) {
            node.kind = child_array ? Kind::array : Kind::object;
            if (value && !clone(node, lookup(value, node.kind))) return child_array ? bad_array : bad_object;
            return insert(mem, extra, std::move(node), parent);
        }
        node.kind = Kind::scalar;
        if (nid == uds_events[6].nid || nid == uds_events[7].nid) {
            if (!value) return bad_value;
            std::string text;
            if (!read_string(mem, value, text)) return invalid;
            node.text = "\"" + text + "\"";
            node.bytes = packed_string(text.size());
        } else if (nid == abin || nid == obin) {
            if (!value) return bad_value;
            if (extra > 65536 || (extra && value > UINT64_MAX - (extra - 1))) return invalid;
            std::vector<uint8_t> data(extra);
            if (mem.read(value, data) != cpu::CopyResult::ok) return invalid;
            constexpr char hex[] = "0123456789ABCDEF";
            for (uint8_t b : data) { node.text += hex[b >> 4]; node.text += hex[b & 15]; }
            node.text += " (Binary)";
            node.bytes = packed_string(extra, true);
        } else if (nid == ab || nid == ob) {
            node.text = uint8_t(value) ? "true" : "false";
            node.bytes = 1;
        } else {
            const bool wide = nid == ai64 || nid == oi64 || nid == au64 || nid == ou64 || nid == ad || nid == od;
            node.bytes = wide ? 9 : 5;
            if (nid == af || nid == of || nid == ad || nid == od) {
                char number[48];
                auto result = std::to_chars(number, number + sizeof(number), real, std::chars_format::general, 6);
                if (result.ec != std::errc{}) return invalid;
                node.text.assign(number, result.ptr);
                node.text += wide ? " (Float64)" : " (Float32)";
            } else if (nid == au || nid == ou || nid == au64 || nid == ou64) {
                node.text = std::to_string(wide ? value : uint32_t(value)) + (wide ? " (UInt64)" : " (UInt32)");
            } else {
                node.text = std::to_string(wide ? int64_t(value) : int32_t(value)) + (wide ? " (Int64)" : " (Int32)");
            }
        }
        return insert(mem, 0, std::move(node), parent);
    }
};
}
