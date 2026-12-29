#pragma once

#include "loader/relocation_inventory.hpp"
#include "ps5/loader.hpp"
#include "services/callback_nids.hpp"

namespace ps5::runtime {
// Only classify the callback argument of a declared import. A writable PLT
// slot never supplies a guest pointer or replaces runtime target resolution.
inline std::map<uint64_t, std::string_view> callback_slots(const loader::Mapping& image,
                                                           const loader::NativeImports& imports) {
    using namespace services;
    std::map<uint64_t, std::string_view> slots;
    if (!imports.valid || imports.abi != 0x209) return slots;

    std::map<uint32_t, std::string_view> arguments;
    for (const auto& ref : imports.symbols) {
        const auto& module = imports.modules.at(ref.module);
        const auto& library = imports.libraries.at(ref.library);
        if (ref.type != 2 || module.version != 0x101 || library.version != 1) continue;
        if (module.dependency == "libc.prx" && module.name == "libc" && library.name == "libc") {
            if (ref.nid == atexit_nid || ref.nid == cxa_atexit_nid)
                arguments.emplace(ref.symbol_index, "rdi");
            if (ref.nid == qsort_nid) arguments.emplace(ref.symbol_index, "rcx");
        }
        if (module.dependency == "libkernel.prx" && module.name == "libkernel" &&
            ((library.name == "libkernel" && ref.nid == thread_create_nid) ||
             (library.name == "libScePosix" && ref.nid == posix_thread_create_nid)))
            arguments.emplace(ref.symbol_index, "rdx");
    }
    // inspect_main validated the complete, non-overlapping write footprints.
    for (const auto& r : image.module.relocations) {
        if (!r.plt || r.type != 7 || r.addend) continue;
        if (auto it = arguments.find(r.symbol); it != arguments.end())
            slots.emplace(image.bias + r.vaddr, it->second);
    }
    return slots;
}
}
