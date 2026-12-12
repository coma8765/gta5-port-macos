#pragma once
#include "loader/module.hpp"
#include <functional>
#include <set>
#include <string_view>

namespace ps5::loader {
using Reader = std::function<std::optional<std::vector<uint8_t>>(std::string_view)>;
struct Mapping {
    std::string name;
    Module module;
    uint64_t bias{};
    std::map<std::string, uint64_t> exports; // absolute guest addresses
    std::set<std::string, std::less<>> functions; // validated STT_FUNC subset

    std::optional<uint64_t> callable(std::string_view symbol) const;
};
struct Binding {
    std::string module, symbol, provider, reason;
    uint64_t target{}, value{}; // absolute 64-bit relocation write
    uint32_t type{};
    bool deferred{};
};
struct Plan {
    std::vector<Mapping> modules; // main first, segment offsets physical
    std::vector<Binding> bindings;
    std::vector<std::string> initialization, blockers;
};
Plan plan(std::string entry, const Reader&,
          const std::map<std::string, uint64_t>& services = {});
}
