#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile::scoped_detail {
// The guest is paused and the output has not been acquired yet. Only
// reuse exact loads in this draw's vertex phase. A hit reuses the first
// protected read, never a result from a previous draw or a vertex lane.
class VertexReads {
    using Block = std::array<uint8_t,64>;
    using Key = std::pair<uint64_t,size_t>;
    std::map<Key,Block> saved;
    Block scratch{};
public:
    std::span<const uint8_t> read(uint64_t at, size_t bytes, auto&& input) {
        if (!bytes || bytes > scratch.size()) throw std::runtime_error("invalid_scoped_vertex_read");
        const Key key{at,bytes};
        const auto it = saved.find(key);
        if (it != saved.end()) return std::span(it->second).first(bytes);
        const auto data = input(at,bytes);
        if (data.size()!=bytes) throw std::runtime_error("unsupported_scoped_effect_vertex");
        // Bound the payload to 256 KiB. Beyond it, new ranges still go
        // through the protected reader. Its scratch may change each call.
        auto& out = saved.size() < 4096 ? saved[key] : scratch;
        std::memcpy(out.data(),data.data(),bytes);
        return std::span(out).first(bytes);
    }
};
}
