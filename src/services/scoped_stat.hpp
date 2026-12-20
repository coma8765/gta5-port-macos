#pragma once

#include "content/internal.hpp"
#include "ps5/cpu.hpp"

#include <array>
#include <map>
#include <string>

namespace ps5::services {
// Primary sceKernelStat (kernel_stat_nid). AnyPS5 7251c7a8, core/libs/
// SceTypes.hpp FileStat, prx/libkernel/File/src/{Open,ArchivedFile}.cpp
// and prx/libc/src/General.cpp CopyGuestPath. One instance per session.
class ScopedStat {
    const content::Tree& tree;
    // Tree exposes no host identity. Assign a nonzero guest inode per exact
    // relative path, including the root. Bound retained names per session.
    std::map<std::string, uint32_t, std::less<>> inodes;

public:
    explicit ScopedStat(const content::Tree& source) : tree(source) {}

    uint32_t stat(cpu::GuestMemory& memory, uint64_t path, uint64_t output) {
        constexpr auto error = [](unsigned n) { return 0x80020000u | n; };
        std::array<uint8_t, 1024> bytes{};
        size_t n = 0;
        for (; n < bytes.size(); ++n) {
            if (!path || path > UINT64_MAX - n ||
                memory.read(path + n, {&bytes[n], 1}) != cpu::CopyResult::ok)
                return error(14); // EFAULT
            if (!bytes[n]) break;
        }
        if (n == bytes.size()) return error(63); // ENAMETOOLONG
        if (!n) return error(2);
        std::string_view name(reinterpret_cast<const char*>(bytes.data()), n);
        const bool directory = name.ends_with('/');
        if (name == "/app0") name = {};
        else if (name.starts_with("/app0/")) name.remove_prefix(6);
        else return error(13); // EACCES
        if (name.starts_with('/')) return error(22);
        if (name.ends_with('/')) name.remove_suffix(1);
        try { content::detail::validate(name); }
        catch (const std::runtime_error&) { return error(22); }
        for (size_t start = 0; start < name.size();) {
            const auto end = name.find('/', start);
            if ((end == name.npos ? name.size() : end) - start > 255) return error(63);
            if (end == name.npos) break;
            start = end + 1;
        }

        std::optional<content::Entry> entry;
        try { entry = tree.stat(name); }
        catch (const std::runtime_error& e) {
            return error(std::string_view(e.what()) == "not_directory" ? 20 : 5);
        }
        if (!entry) return error(2);
        if (directory && !entry->directory) return error(20);
        if (entry->size > INT64_MAX) return error(84); // EOVERFLOW

        // Explicit little-endian layout. Device, ownership, timestamps,
        // flags, generation and padding remain zero. Use 512-byte regular
        // file blocks and the archive directory transfer size.
        std::array<uint8_t, 120> result{};
        if (!output || output > UINT64_MAX - (result.size() - 1)) return error(14);
        auto inode = inodes.find(name);
        const bool fresh = inode == inodes.end();
        if (fresh) {
            if (inodes.size() >= 65536) return error(12);
            inode = inodes.emplace(std::string(name), uint32_t(inodes.size() + 1)).first;
        }
        auto put = [&](size_t offset, auto value) {
            for (size_t i = 0; i < sizeof(value); ++i)
                result[offset + i] = uint8_t(value >> (8 * i));
        };
        put(4, inode->second);
        put(8, uint16_t(entry->directory ? 0040555 : 0100444));
        put(10, uint16_t(entry->directory ? 2 : 1));
        put(72, entry->size);
        put(80, (entry->size + 511) / 512);
        put(88, uint32_t(entry->directory ? 0x10000 : 512));
        if (memory.write(output, result) == cpu::CopyResult::ok) return 0;
        if (fresh) inodes.erase(inode);
        return error(14);
    }
};
}
