#pragma once
#include "ps5/loader.hpp"

namespace ps5::loader {
enum class InitializerOwner { none, loader, entry };
struct ModuleStartup {
    size_t index; // Index in Plan::modules, in dependency-first execution order.
    InitializerOwner owner;
};

// Supply the unbiased direct CALL target only after verifying the native
// entry instructions. Generated ELF constructors instead belong to the loader.
std::vector<ModuleStartup> initializer_plan(const Plan&,
                                           std::optional<uint64_t> entry_call = std::nullopt);
}
