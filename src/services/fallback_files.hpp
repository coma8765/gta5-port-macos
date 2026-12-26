#pragma once

#include "services/archive_probe.hpp"

#include "content/internal.hpp"
#include "ps5/cpu.hpp"
#include "services/scoped_file_meta.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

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

// AnyPS5 7251c7a8 core/libs/prx/libkernel/{KernelErrors.hpp,File/include/FileFlags.hpp,
// File/src/Open.cpp,File/src/Stdio.cpp}. Read-only files and directories under the borrowed
// session tree are supported. Descriptors never refer to host handles.
class FallbackFiles {
    friend struct Batch2;
    struct File {
        std::string path;
        uint64_t size, position{};
        bool directory{};
        std::vector<content::Entry> children{};
    };
    struct Stream {
        File file;
        bool eof{}, failed{};
    };
    std::map<uint64_t, Stream> streams;
    const content::Tree& tree;
    std::map<uint32_t, File> files;
    uint32_t next_fd = 3;

    // Open and Close return int. Read, Pread and Lseek widen signed errors.
    static constexpr uint32_t error(unsigned number) { return 0x80020000u | number; }
    static constexpr uint64_t io_error(unsigned number) { return 0xffffffff00000000ull | error(number); }

    uint32_t open_file(cpu::GuestMemory& memory, uint64_t address, uint32_t flags, bool allow_directory = true) {
        if ((flags & 3) == 3) return error(22);
        if (flags & (3 | 8 | 0x200 | 0x400)) return error(30); // write, append, create, truncate
        // FileFlags.hpp: an O_DIRECTORY lookup must never yield a regular fd.
        constexpr uint32_t directory_only = 0x20000;
        if (flags & ~directory_only) return error(22);
        if (!address) return error(14);

        // Same CopyGuestPath limit as sceKernelStat (including NUL).
        std::string path;
        for (uint64_t i = 0; ; ++i) {
            if (i == 1024) return error(63);
            uint8_t byte{};
            if (address > UINT64_MAX - i ||
                memory.read(address + i, {&byte, 1}) != cpu::CopyResult::ok)
                return error(14);
            if (!byte) break;
            path.push_back(static_cast<char>(byte));
        }
        if (path.empty()) return error(2);
        if (path == "/app0") path += "/";
        if (!path.starts_with("/app0/")) return error(13);
        path.erase(0, 6);
        const bool trailing = path.ends_with('/');
        if (trailing && path.size() > 1) path.pop_back();
        try { content::detail::validate(path); }
        catch (const std::runtime_error&) { return error(22); }

        for (std::string_view tail(path); !tail.empty();) {
            const auto slash = tail.find('/');
            if (tail.substr(0, slash).size() > 255) return error(63);
            if (slash == tail.npos) break;
            tail.remove_prefix(slash + 1);
        }
        if (files.size() + streams.size() >= 64 || next_fd > INT32_MAX) return error(24);
        try {
            const auto entry = tree.stat(path);
            if (!entry) return error(2);
            if (entry->directory) {
                if (!allow_directory) return error(21);
                auto children = tree.list(path);
                if (children.size() > 65534) return error(12);
                for (const auto& child : children) {
                    if (child.name.size() > 255) return error(63);
                    if (child.name.empty() || child.name.find('/') != std::string::npos) return error(22);
                    content::detail::validate(child.name);
                }
                files.emplace(next_fd, File{std::move(path), 0, 0, true, std::move(children)});
                return next_fd++;
            }
            if (trailing || (flags & directory_only)) return error(20);
            if (entry->size > INT64_MAX) return error(84);
            files.emplace(next_fd, File{std::move(path), entry->size});
            return next_fd++;
        } catch (const std::runtime_error& e) {
            return error(std::string_view(e.what()) == "not_directory" ? 20 : 5);
        }
    }

    // AnyPS5 7251c7a8 File/src/DirectoryDescriptor.cpp. Guest cursors
    // count entries. Record headers use the same session inode IDs as stat.
    uint32_t entries(File& file, cpu::GuestMemory& memory, uint64_t dest,
                     uint32_t limit, uint64_t base) {
        if (!file.directory) return error(22);
        if (!dest) return error(14);
        if (!limit || limit > INT32_MAX) return error(22);
        limit = std::min(limit, 1u << 20);
        auto cursor = file.position;
        std::vector<uint8_t> out;
        while (cursor < file.children.size() + 2) {
            auto path = file.path;
            std::string_view name = ".";
            bool directory = true;
            if (cursor == 1) {
                name = "..";
                const auto slash = path.rfind('/');
                path.resize(slash == path.npos ? 0 : slash);
            } else if (cursor >= 2) {
                const auto& child = file.children[cursor - 2];
                name = child.name;
                directory = child.directory;
                if (!path.empty()) path += '/';
                path += name;
            }
            const uint16_t length = (8 + name.size() + 4) & ~size_t{3};
            if (out.size() + length > limit) {
                if (out.empty()) return error(22);
                break;
            }
            const auto inode = metadata.number(path);
            if (!inode) return error(12);
            const auto at = out.size();
            out.resize(at + length);
            std::memcpy(out.data() + at, &inode, 4);
            std::memcpy(out.data() + at + 4, &length, 2);
            out[at + 6] = directory ? 4 : 8;
            out[at + 7] = uint8_t(name.size());
            std::memcpy(out.data() + at + 8, name.data(), name.size());
            ++cursor;
        }
        if (!out.empty() && (dest > UINT64_MAX - (out.size() - 1) ||
            memory.write(dest, out) != cpu::CopyResult::ok)) return error(14);
        if (base && (base > UINT64_MAX - 7 ||
            memory.write(base, std::bit_cast<std::array<uint8_t, 8>>(file.position)) != cpu::CopyResult::ok))
            return error(14);
        file.position = cursor;
        return uint32_t(out.size());
    }

    static uint64_t seek(File& file, uint64_t offset, uint32_t whence) {
        if (whence > 2) return io_error(22);
        const uint64_t base = whence == 0 ? 0 : whence == 1 ? file.position :
            file.directory ? file.children.size() + 2 : file.size;
        if (offset > INT64_MAX) {
            // Unsigned magnitude also handles INT64_MIN.
            if (0 - offset > base) return io_error(22);
        } else if (offset > INT64_MAX - base) return io_error(84);
        file.position = base + offset;
        return file.position;
    }

    uint64_t stdio(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& [open, close, read, line, get, seek1, seek2, tell, tell2, eof, error_id] = fallback_stdio_nids;
        if (nid == open) {
            std::string mode;
            for (unsigned i = 0; i < 3; ++i) {
                uint8_t c{};
                if (!r.rsi || r.rsi > UINT64_MAX - i ||
                    memory.read(r.rsi + i, {&c, 1}) != cpu::CopyResult::ok) return 0;
                if (!c) break;
                mode.push_back(char(c));
            }
            if (mode != "r" && mode != "rb") return 0;
            const auto fd = open_file(memory, r.rdi, 0, false);
            if (fd > INT32_MAX) return 0;
            const auto token = 0x400000000000ull + 16ull * fd;
            streams.emplace(token, Stream{std::move(files.at(fd))});
            files.erase(fd);
            return token;
        }
        const auto token = nid == read ? r.rcx : nid == line ? r.rdx : r.rdi;
        const auto it = streams.find(token);
        if (it == streams.end()) throw std::runtime_error("invalid_guest_stream");
        if (nid == close) { streams.erase(it); return 0; }
        auto& stream = it->second;
        auto& file = stream.file;
        if (nid == tell || nid == tell2) return file.position;
        if (nid == error_id) return stream.failed;
        if (nid == eof) return stream.eof;
        if (nid == seek1 || nid == seek2) {
            if (seek(file, r.rsi, uint32_t(r.rdx)) > INT64_MAX) return UINT32_MAX;
            stream.eof = false;
            return 0;
        }
        uint64_t requested = 1;
        if (nid == read) {
            if (!r.rsi || !r.rdx) return 0;
            if (r.rdx > UINT64_MAX / r.rsi) { stream.failed = true; return 0; }
            requested = r.rsi * r.rdx;
        } else if (nid == line) {
            if (int32_t(r.rsi) <= 0) return 0;
            requested = uint32_t(r.rsi) - 1;
        } else if (nid != get) throw std::runtime_error("unsupported_fallback_stream");
        const auto count = std::min(requested, file.size - std::min(file.position, file.size));
        if (count > (1u << 20)) throw std::runtime_error("fallback_stream_limit");
        const uint64_t failure = nid == get ? UINT32_MAX : 0;
        if (!count && requested) { stream.eof = true; return failure; }
        content::Bytes data;
        try { if (count) data = tree.read(file.path, file.position, count); }
        catch (const std::runtime_error&) { stream.failed = true; return failure; }
        if (data.size() != count) { stream.failed = true; return failure; }
        if (nid == get) { ++file.position; return data.front(); }
        auto consumed = count;
        bool hit_eof = count < requested;
        if (nid == line) {
            const auto newline = std::ranges::find(data, uint8_t(10));
            if (newline != data.end()) {
                consumed = size_t(newline - data.begin()) + 1;
                data.resize(consumed);
                hit_eof = false;
            }
            data.push_back(0);
        }
        if (!r.rdi || data.size() - 1 > UINT64_MAX - r.rdi ||
            memory.write(r.rdi, data) != cpu::CopyResult::ok) {
            stream.failed = true;
            return 0;
        }
        archive_probe(memory, file.path, file.position, r.rdi, std::span(data).first(consumed));
        file.position += consumed;
        stream.eof |= hit_eof;
        return nid == line ? r.rdi : consumed / r.rsi;
    }

public:
    template<class A> void checkpoint(A& ar) {
        ar(streams, files, next_fd, metadata);
        if (!ar.loading()) return;
        const auto check = [&](const File& file) {
            content::detail::validate(file.path);
            const auto entry = tree.stat(file.path);
            if (!entry || entry->directory != file.directory || (!file.directory && entry->size != file.size))
                throw std::runtime_error("checkpoint_file_changed");
            if (!file.directory) return;
            const auto children = tree.list(file.path);
            if (children.size() > 65534 || children.size() != file.children.size())
                throw std::runtime_error("checkpoint_directory_changed");
            for (size_t i = 0; i < children.size(); ++i) {
                const auto& a = children[i];
                const auto& b = file.children[i];
                if (a.name.size() > 255 || a.name != b.name || a.size != b.size || a.directory != b.directory)
                    throw std::runtime_error("checkpoint_directory_changed");
            }
        };
        for (const auto& item : files) check(item.second);
        for (const auto& item : streams) check(item.second.file);
    }

    ScopedFileMeta metadata;

    bool owns_fd(uint32_t fd) const { return files.contains(fd); }
    bool owns_stream(uint64_t token) const { return streams.contains(token); }

    explicit FallbackFiles(const content::Tree& source) : tree(source) {}

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        if (std::ranges::count(scoped_fd_meta_nids, nid))
            return metadata.descriptor(nid, memory, r, files);
        if (std::ranges::count(scoped_position_nids, nid))
            return ScopedFileMeta::position(nid, memory, r, streams);
        if (std::ranges::count(fallback_stdio_nids, nid)) return stdio(nid, memory, r);
        const auto& [open_id, read_id, pread_id, seek_id, close_id, dents_id, entries_id] = fallback_file_nids;
        if (std::ranges::count(readonly_mutation_nids, nid))
            return error(30); // EROFS
        if (nid == open_id) return open_file(memory, r.rdi, uint32_t(r.rsi));
        const auto fd = uint32_t(r.rdi);
        if (nid == close_id) return files.erase(fd) ? 0 : error(9);
        if (nid == dents_id || nid == entries_id) {
            const auto it = files.find(fd);
            if (it == files.end()) return error(9);
            return entries(it->second, memory, r.rsi, uint32_t(r.rdx), nid == entries_id ? r.rcx : 0);
        }
        if (nid != read_id && nid != pread_id && nid != seek_id)
            throw std::runtime_error("unsupported_fallback_file");
        const auto it = files.find(fd);
        if (it == files.end()) return io_error(9);
        auto& file = it->second;
        if (nid == seek_id) return seek(file, r.rsi, uint32_t(r.rdx));

        if (file.directory) return io_error(21);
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
        archive_probe(memory, file.path, at, r.rsi, bytes);
        if (nid == read_id) file.position += count;
        return count;
    }
};
}
