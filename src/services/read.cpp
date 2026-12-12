#include "services/read.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace ps5::services {
void Files::preopen(uint64_t handle, std::vector<uint8_t> data) {
    if (!files.emplace(handle, File{std::move(data)}).second)
        throw std::invalid_argument("duplicate_handle");
}

int64_t Files::read(cpu::GuestMemory& memory, uint64_t handle, uint64_t destination,
                    uint64_t length) {
    auto it = files.find(handle);
    if (it == files.end()) return -9;
    auto& file = it->second;
    auto remaining = std::span<const uint8_t>(file.bytes).subspan(file.position);
    auto count = std::min<uint64_t>(length, remaining.size());
    if (!count) return 0;
    if (memory.write(destination, remaining.first(count)) != cpu::CopyResult::ok) return -14;
    file.position += count;
    return static_cast<int64_t>(count);
}
}
