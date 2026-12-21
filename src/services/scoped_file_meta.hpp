#pragma once

#include "ps5/cpu.hpp"

#include <bit>
#include <map>
#include <string_view>

namespace ps5::services {
// claimore22/ps5rs 6122a08e data/stubs/by_library/{libkernel,libc}.txt.
// Separate groups so existing trap indices and stdio argument routing stay intact.
inline constexpr std::array<std::string_view, 3> scoped_fd_meta_nids{
    "kBwCPsYX-m4", "fTx66l5iWIA", "VW3TVZiM4-E" // sceKernelFstat, Fsync, Ftruncate
};
inline constexpr std::array<std::string_view, 2> scoped_position_nids{
    "SHlt7EhOtqA", "7PkSz+qnTto" // fgetpos, fsetpos
};

// AnyPS5 7251c7a8 core/libs/SceTypes.hpp FileStat and
// prx/libkernel/File/src/{Stdio,ArchivedFile}.cpp. Path and descriptor
// lookups must share this session's inode table. Tree has no host IDs.
class ScopedFileMeta {
    std::map<std::string, uint32_t, std::less<>> inodes;
    static constexpr uint32_t error(unsigned n) { return 0x80020000u | n; }

public:
    template<class A> void checkpoint(A& ar) { ar(inodes); }

    uint32_t number(std::string_view path) {
        if (const auto it = inodes.find(path); it != inodes.end()) return it->second;
        if (inodes.size() >= 65536) return 0;
        return inodes.emplace(std::string(path), uint32_t(inodes.size() + 1)).first->second;
    }

    uint32_t copy_out(cpu::GuestMemory& memory, uint64_t output, std::string_view name,
                      uint64_t size, bool directory) {
        if (size > INT64_MAX) return error(84);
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
        put(8, uint16_t(directory ? 0040555 : 0100444));
        put(10, uint16_t(directory ? 2 : 1));
        put(72, size);
        put(80, (size + 511) / 512);
        put(88, uint32_t(directory ? 0x10000 : 512));
        if (memory.write(output, result) == cpu::CopyResult::ok) return 0;
        if (fresh) inodes.erase(inode);
        return error(14);
    }

    // Only open, read-only app0 files reach this point. There are no dirty
    // buffers to flush. Truncation matches archived file EINVAL.
    uint32_t descriptor(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                        const auto& files) {
        const auto& [stat, sync, truncate] = scoped_fd_meta_nids;
        if (nid != stat && nid != sync && nid != truncate)
            throw std::runtime_error("unsupported_file_metadata");
        if (nid == truncate && r.rsi > INT64_MAX) return error(22);
        const auto it = files.find(uint32_t(r.rdi));
        if (it == files.end()) return error(9);
        if (nid == truncate) return error(22);
        if (nid == sync) return 0;
        return copy_out(memory, r.rsi, it->second.path, it->second.size, it->second.directory);
    }

    // AnyPS5 7251c7a8 prx/libc/src/FileAndHeap.cpp:1401-1433.
    // Guest fpos_t is a signed 64-bit offset. A successful SEEK_SET
    // clears EOF while retaining the stream's error indicator.
    static uint32_t position(std::string_view nid, cpu::GuestMemory& memory,
                             const cpu::Registers& r, auto& streams) {
        const auto& [get, set] = scoped_position_nids;
        if (nid != get && nid != set) throw std::runtime_error("unsupported_stream_position");
        const auto it = streams.find(r.rdi);
        if (it == streams.end()) throw std::runtime_error("invalid_guest_stream");
        auto& stream = it->second;
        std::array<uint8_t, 8> bytes{};
        if (!r.rsi || r.rsi > UINT64_MAX - 7 || memory.read(r.rsi, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_guest_position");
        if (nid == get) {
            bytes = std::bit_cast<decltype(bytes)>(stream.file.position);
            if (memory.write(r.rsi, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_guest_position");
        } else {
            const auto offset = std::bit_cast<uint64_t>(bytes);
            if (offset > INT64_MAX) return UINT32_MAX;
            stream.file.position = offset;
            stream.eof = false;
        }
        return 0;
    }
};
}
