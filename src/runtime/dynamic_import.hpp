#pragma once
#include "runtime/native_startup.hpp"

namespace ps5::runtime {
// The prepared loader plan owns the binding for the lifetime of this cache entry.
struct DynamicImport {
    const loader::Binding* binding;
    std::optional<Service> service;
    uint64_t operation{};
    bool matches{};
    bool scalar{};
    bool ordinary{};
};

DynamicImport dynamic_import(const loader::Binding& binding, uint64_t pc);
}
