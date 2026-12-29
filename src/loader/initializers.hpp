#pragma once
#include "ps5/loader.hpp"

namespace ps5::loader {
enum class InitializerOwner { none, loader, entry };
struct ModuleStartup {
    size_t index; // Index in Plan::modules, in dependency-first execution order.
    InitializerOwner owner;
};

// Supply the unbiased direct CALL target only after verifying the native
// entry instructions. The scoped launcher can also own initialization of
// its verified PRXs. Generated ELF constructors belong to the loader.
std::vector<ModuleStartup> initializer_plan(const Plan&,
                                           std::optional<uint64_t> entry_call = std::nullopt,
                                           bool native_dependencies = false);

struct Constructor {
    uint64_t address;
    std::string_view owner;
};

// Without a reader every array entry must have an exact relocation. With
// a reader, also compare the final value in the guest mapping to the plan.
std::vector<Constructor> resolve_initializers(const Plan&, std::span<const ModuleStartup>, bool finalize,
                                              const std::function<uint64_t(uint64_t)>& read = {});
}
