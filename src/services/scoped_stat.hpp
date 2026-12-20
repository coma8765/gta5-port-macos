#pragma once

#include "content/internal.hpp"
#include "ps5/cpu.hpp"

#include <array>
#include "services/scoped_file_meta.hpp"
#include <string>

namespace ps5::services {
// Primary sceKernelStat (kernel_stat_nid). AnyPS5 7251c7a8, core/libs/
// SceTypes.hpp FileStat, prx/libkernel/File/src/{Open,ArchivedFile}.cpp
// and prx/libc/src/General.cpp CopyGuestPath. One instance per session.
class ScopedStat {
    const content::Tree& tree;
    ScopedFileMeta& metadata;

public:
    ScopedStat(const content::Tree& source, ScopedFileMeta& meta) : tree(source), metadata(meta) {}

    uint32_t stat(cpu::GuestMemory& memory, uint64_t path, uint64_t output,
                  std::string_view temporary = {}) {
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
        // Empty session-local namespace. Never forward temporary paths to the source tree.
        if (!temporary.empty() && name.starts_with(temporary)) {
            const auto tail = name.substr(temporary.size());
            if (tail.empty() || tail == "/")
                return metadata.copy_out(memory, output, temporary, 0, true);
            if (tail.starts_with('/')) {
                try { content::detail::validate(tail.substr(1)); }
                catch (const std::runtime_error&) { return error(22); }
                return error(2);
            }
        }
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
        return metadata.copy_out(memory, output, name, entry->size, entry->directory);
    }
};
}
