#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <string_view>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv
inline constexpr auto kernel_stat_nid = "eV9wAD2riIA";
inline constexpr uint32_t kernel_enoent = 0x80020002u;

inline bool kernel_stat_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libkernel.prx", kernel_stat_nid);
}

// sceKernelStat(const char*, FileStat*) -> int32_t. The caller pins one
// independent save filename in a known-empty offline namespace. Lookup
// fails before FileStat copy-out, so no host path or output access occurs.
// https://github.com/boykopovar/AnyPS5/blob/18251e626141b2f8d3b6e8459270738d8a61b1d1/core/libs/prx/libkernel/File/src/Open.cpp#L702-L742
// https://www.psdevwiki.com/ps5/Talk:Error_Codes (SCE_KERNEL_ERROR_ENOENT)
inline uint32_t save_stat(cpu::GuestMemory& memory, uint64_t path, uint64_t output,
                          std::string_view expected_path) {
    constexpr size_t path_capacity = 64;
    if (expected_path.empty() || expected_path.size() >= path_capacity ||
        expected_path.find('\0') != std::string_view::npos)
        throw std::runtime_error("unsupported_save_path");
    if (!output) throw std::runtime_error("invalid_stat_output");
    if (!path || path > UINT64_MAX - expected_path.size())
        throw std::runtime_error("save_path_unreadable");
    for (size_t i = 0; i <= expected_path.size(); ++i) {
        uint8_t byte{};
        if (memory.read(path + i, {&byte, 1}) != cpu::CopyResult::ok)
            throw std::runtime_error("save_path_unreadable");
        const auto expected = i == expected_path.size() ? 0 : static_cast<uint8_t>(expected_path[i]);
        if (byte != expected) throw std::runtime_error("unsupported_save_path");
    }
    return kernel_enoent;
}
}
