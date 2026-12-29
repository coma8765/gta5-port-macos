#pragma once
#include "services/guest_files.hpp"

namespace ps5::services {
// ps5rs 6122a08e libScePosix and libkernel. The POSIX wrappers in AnyPS5
// libkernel/File/src/Stdio.cpp return -1 and publish the calling thread's
// errno. The kernel entry point returns the encoded error directly.
inline constexpr std::string_view kernel_fchmod_nid = "UtszJWHrDcA";
inline constexpr std::array<std::string_view, 16> posix_io_nids{
    "wuCroIGjt2g", "AqBioC2vF3I", "Oy6IpwgtYOk", "mqQMh1zPPT8", // open, read, lseek, fstat
    "ih4CD9-gghM", "n01yNbQO5W4", "+0EDo7YzcoU", "FN4gaPmuFV8", // ftruncate, fchmod, futimes, write
    "aNeavPDNKzA", "hI7oVeOluPM", // sendmsg, recvmsg
    "JGMio+21L4c", "z0dtnPxYgtg", "NN01qLRhiqU", "c7ZnT7V1B98", "VAzswvTOCzI", "GDuV00CHrUg"
    // mkdir, chmod, rename, rmdir, unlink, utimes (readonly_mutation_nids order)
};

inline uint64_t scoped_posix_io(std::string_view nid, GuestFiles& files, cpu::GuestMemory& memory,
                                 const cpu::Registers& r, uint64_t error_slot) {
    const auto fd = uint32_t(r.rdi);
    if (nid == kernel_fchmod_nid)
        return files.owns_fd(fd) ? 0x8002001eu : 0x80020009u;
    const auto& [open, read, seek, stat, truncate, chmod, times, write, send, receive,
                 mkdir, path_mode, rename, rmdir, unlink, utimes] = posix_io_nids;
    const bool wide = nid == read || nid == seek || nid == write || nid == send || nid == receive;
    auto fail = [&](uint32_t code) -> uint64_t {
        if (!error_slot || error_slot > UINT64_MAX - 3 ||
            memory.write(error_slot, std::bit_cast<std::array<uint8_t, 4>>(code)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_errno");
        return wide ? UINT64_MAX : UINT32_MAX;
    };
    // Successful off_t values may have the same low word as a kernel
    // error. Only a sign-extended error can fail a 64-bit operation.
    auto invoke = [&](std::string_view operation) {
        const auto result = files.dispatch(operation, memory, r);
        return (wide ? result > INT64_MAX : result > INT32_MAX) ? fail(result & 0xffff) : result;
    };
    if (nid == open) return invoke(fallback_file_nids[0]);
    if (nid == read) return invoke(fallback_file_nids[1]);
    if (nid == seek) return invoke(fallback_file_nids[3]);
    if (nid == stat) return invoke(scoped_fd_meta_nids[0]);
    if (nid == truncate) return invoke(scoped_fd_meta_nids[2]);
    if (nid == chmod || nid == times) return fail(files.owns_fd(fd) ? 30 : 9);
    // The offline socket provider never issues a socket. A live guest
    // file or console is ENOTSOCK, an unknown descriptor is EBADF.
    if (nid == send || nid == receive) return fail(files.owns_fd(fd) || fd <= 2 ? 38 : 9);
    if (nid == write) {
        if (r.rdx > INT64_MAX) return fail(22);
        if (fd != 1 && fd != 2) return fail(9); // app0 descriptors are read-only
        // Same silent console policy as scoped printf. Consume a bounded
        // short write, without exposing any guest output to the host.
        const auto count = std::min<uint64_t>(r.rdx, 1u << 20);
        if (count && (!r.rsi || r.rsi > UINT64_MAX - (count - 1))) return fail(14);
        std::array<uint8_t, 4096> buffer;
        for (uint64_t offset = 0; offset < count; offset += buffer.size()) {
            const auto n = std::min<uint64_t>(count - offset, buffer.size());
            if (memory.read(r.rsi + offset, std::span(buffer).first(n)) != cpu::CopyResult::ok)
                return offset ? offset : fail(14);
        }
        return count;
    }
    const auto index = std::ranges::find(posix_io_nids, nid) - posix_io_nids.begin();
    constexpr auto start = posix_io_nids.size() - readonly_mutation_nids.size();
    if (index < start || index >= posix_io_nids.size()) throw std::runtime_error("invalid_posix_file_call");
    GuestFilePath path;
    if (const auto error = path.parse(memory, r.rdi)) return fail(error & 0xffff);
    if (nid == rename)
        if (const auto error = path.parse(memory, r.rsi)) return fail(error & 0xffff);
    return invoke(readonly_mutation_nids[index - start]);
}
}
