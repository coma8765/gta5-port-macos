#pragma once

#include "ps5/content.hpp"

#include <stdexcept>

namespace ps5::runtime {
inline constexpr uint64_t module_read_budget = content::snapshot_limit;

// The content API bounds individual reads. A module can span several reads
// without increasing the aggregate preflight budget.
inline content::Bytes read_module(const content::Tree& tree, std::string_view path, uint64_t size) {
    if (size > module_read_budget) throw std::runtime_error("module_read_limit");
    return content::read_snapshot(tree, path, size);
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
