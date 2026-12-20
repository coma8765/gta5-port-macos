#pragma once

#include "ps5/content.hpp"

#include <algorithm>
#include <stdexcept>

namespace ps5::runtime {
inline constexpr uint64_t module_read_budget = 256u << 20;

// The content API bounds individual reads. A module can span several reads
// without increasing the aggregate preflight budget.
inline content::Bytes read_module(const content::Tree& tree, std::string_view path, uint64_t size) {
    constexpr size_t chunk = 64u << 20;
    if (size > module_read_budget) throw std::runtime_error("module_read_limit");
    if (size <= chunk) return tree.read(path, 0, size);
    content::Bytes result;
    result.reserve(size);
    while (result.size() < size) {
        const auto count = std::min<uint64_t>(chunk, size - result.size());
        auto part = tree.read(path, result.size(), count);
        if (part.size() != count) throw std::runtime_error("short_module_read");
        result.insert(result.end(), part.begin(), part.end());
    }
    return result;
}

inline std::optional<content::Bytes> read_planned_module(const content::Tree& tree, std::string_view path,
                                                         uint64_t& remaining) {
    auto item = tree.stat(path);
    if (!item) return std::nullopt;
    if (item->directory) throw std::runtime_error("not_regular_file");
    if (item->size > remaining) throw std::runtime_error("module_read_limit");
    remaining -= item->size;
    return read_module(tree, path, item->size);
}
}
