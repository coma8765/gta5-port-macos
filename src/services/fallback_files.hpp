#pragma once

#include "content/internal.hpp"
#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace ps5::services {
// libkernel.txt, claimore22/ps5rs 6122a08e. Open, Read, Pread, Lseek, Close.
inline constexpr std::array<std::string_view, 5> fallback_file_nids{
    "1G3lF1Gg1k8", "Cg4srZ6TKbU", "+r3rMFwItV4", "oib76F-12fk", "UK2Tl2DWUns"
};

// AnyPS5 7251c7a8 core/libs/prx/libkernel/{KernelErrors.hpp,File/include/FileFlags.hpp,
// File/src/Open.cpp,File/src/Stdio.cpp}. Only regular files under the borrowed
// session tree are supported. Descriptors never refer to host handles.
class FallbackFiles {
    struct File {
        std::string path;
        uint64_t size, position{};
    };
    const content::Tree& tree;
    std::map<uint32_t, File> files;
    uint32_t next_fd = 3;

    // Open and Close return int. Read, Pread and Lseek widen signed errors.
    static constexpr uint32_t error(unsigned number) { return 0x80020000u | number; }
    static constexpr uint64_t io_error(unsigned number) { return 0xffffffff00000000ull | error(number); }

    uint32_t open_file(cpu::GuestMemory& memory, uint64_t address, uint32_t flags) {
        if ((flags & 3) == 3) return error(22);
        if (flags & (3 | 8 | 0x200 | 0x400)) return error(30); // write, append, create, truncate
        if (flags) return error(22);
        if (!address) return error(14);

        std::string path;
        for (uint64_t i = 0; ; ++i) {
            if (i == 4096) return error(63);
            uint8_t byte{};
            if (address > UINT64_MAX - i ||
                memory.read(address + i, {&byte, 1}) != cpu::CopyResult::ok)
                return error(14);
            if (!byte) break;
            path.push_back(static_cast<char>(byte));
        }
        if (path == "/app0" || path == "/app0/") return error(21);
        if (!path.starts_with("/app0/")) return error(13);
        path.erase(0, 6);
        try { content::detail::validate(path); }
        catch (const std::runtime_error&) { return error(22); }

        if (files.size() >= 64 || next_fd > INT32_MAX) return error(24);
        try {
            const auto entry = tree.stat(path);
            if (!entry) return error(2);
            if (entry->directory) return error(21);
            if (entry->size > INT64_MAX) return error(84);
            files.emplace(next_fd, File{std::move(path), entry->size});
            return next_fd++;
        } catch (const std::runtime_error&) { return error(5); }
    }

    static uint64_t seek(File& file, uint64_t offset, uint32_t whence) {
        if (whence > 2) return io_error(22);
        const uint64_t base = whence == 0 ? 0 : whence == 1 ? file.position : file.size;
        if (offset > INT64_MAX) {
            // Unsigned magnitude also handles INT64_MIN.
            if (0 - offset > base) return io_error(22);
        } else if (offset > INT64_MAX - base) return io_error(84);
        file.position = base + offset;
        return file.position;
    }

public:
    explicit FallbackFiles(const content::Tree& source) : tree(source) {}

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& [open_id, read_id, pread_id, seek_id, close_id] = fallback_file_nids;
        if (nid == open_id) return open_file(memory, r.rdi, uint32_t(r.rsi));
        const auto fd = uint32_t(r.rdi);
        if (nid == close_id) return files.erase(fd) ? 0 : error(9);
        if (nid != read_id && nid != pread_id && nid != seek_id)
            throw std::runtime_error("unsupported_fallback_file");
        const auto it = files.find(fd);
        if (it == files.end()) return io_error(9);
        auto& file = it->second;
        if (nid == seek_id) return seek(file, r.rsi, uint32_t(r.rdx));

        const auto at = nid == pread_id ? r.rcx : file.position;
        if (at > INT64_MAX || r.rdx > INT64_MAX) return io_error(22);
        if (!r.rdx) return 0;
        if (!r.rsi || r.rsi > UINT64_MAX - (r.rdx - 1)) return io_error(14);
        if (at >= file.size) return 0;
        // Return a short read for large requests. Never buffer the entire file.
        const auto count = std::min<uint64_t>({r.rdx, file.size - at, 1u << 20});
        content::Bytes bytes;
        try { bytes = tree.read(file.path, at, count); }
        catch (const std::runtime_error&) { return io_error(5); }
        if (bytes.size() != count) return io_error(5);
        if (memory.write(r.rsi, bytes) != cpu::CopyResult::ok) return io_error(14);
        if (nid == read_id) file.position += count;
        return count;
    }
};
}
