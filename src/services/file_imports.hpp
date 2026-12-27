#pragma once
#include "services/save_stat.hpp"
#include <algorithm>
#include <array>
#include <span>
#include <string_view>

namespace ps5::services {
// libkernel.txt, claimore22/ps5rs 6122a08e. Open, Read, Pread, Lseek, Close, Getdents, Getdirentries.
// ps5rs 6122a08e libkernel: mkdir, chmod, rename, rmdir, unlink, utimes.
// Like write-mode open, reject mutations before resolving any host paths.
inline constexpr std::array<std::string_view, 6> readonly_mutation_nids{
    "1-LFLmRFxxM", "fgIsQ10xYVA", "52NcYU9+lEo", "naInUjYt3so", "AUXVxWeJU-A", "0Cq8ipKr9n0"
};

inline constexpr std::array<std::string_view, 7> fallback_file_nids{
    "1G3lF1Gg1k8", "Cg4srZ6TKbU", "+r3rMFwItV4", "oib76F-12fk", "UK2Tl2DWUns",
    "j2AIqSqJP0w", "taRWhTJFTgE"
};

// libc.txt, same revision. AnyPS5 libc/src/FileAndHeap.cpp:709,1247,1356-1399.
// Read-only FILE operations use opaque session tokens, never host pointers.
inline constexpr std::array<std::string_view, 11> fallback_stdio_nids{
    "xeYO4u7uyJ0", "uodLYyUip20", "lbB+UlZqVG0", "KdP-nULpuGw", "AEuF3F2f8TA",
    "rQFVBXp-Cxg", "pkYiKw09PRA", "Qazy8LmXTvw", "5qP1iVQkdck", "LxcEU+ICu8U", "AHxyhN96dy4"
};

// claimore22/ps5rs 6122a08e data/stubs/by_library/{libkernel,libc}.txt.
// Separate groups so existing trap indices and stdio argument routing stay intact.
inline constexpr std::array<std::string_view, 3> scoped_fd_meta_nids{
    "kBwCPsYX-m4", "fTx66l5iWIA", "VW3TVZiM4-E" // sceKernelFstat, Fsync, Ftruncate
};
inline constexpr std::array<std::string_view, 2> scoped_position_nids{
    "SHlt7EhOtqA", "7PkSz+qnTto" // fgetpos, fsetpos
};

struct FileImports {
    std::string_view module;
    std::span<const std::string_view> nids;
};
inline constexpr FileImports file_groups[]{
    {"libkernel.prx", fallback_file_nids},
    {"libkernel.prx", readonly_mutation_nids},
    {"libkernel.prx", scoped_fd_meta_nids},
    {"libc.prx", fallback_stdio_nids},
    {"libc.prx", scoped_position_nids},
};

// Path stat already has a primary slot shared with the offline save probe.
constexpr bool file_import(std::string_view module, std::string_view nid) {
    if (module == "libkernel.prx" && nid == kernel_stat_nid) return true;
    for (const auto& group : file_groups)
        if (module == group.module && std::ranges::count(group.nids, nid)) return true;
    return false;
}
}
