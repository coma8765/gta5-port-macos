#pragma once

#include "services/fallback_libc.hpp"
#include "services/scoped_vsnprintf.hpp"

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/{libc,libkernel}.txt.
inline constexpr std::array<std::string_view, 5> extra_libc_nids{
    "5TjaJwkLWxE", "GMpvxPFW924", "rWSuTWY2JN0", "tcVi5SivF7Q", "MpxhMh8QFro"
};
inline constexpr std::array<std::string_view, 1> extra_kernel_nids{"4wSze92BhLI"};

// Validate every byte consumed by the offline stdout/stderr sink. No host
// file descriptors, file handles or guest strings are passed through.
inline bool console_readable(cpu::GuestMemory& memory, uint64_t address, uint64_t bytes) {
    if (!bytes) return true;
    if (!address || bytes - 1 > UINT64_MAX - address) return false;
    if (bytes > (1u << 20)) throw std::runtime_error("console_write_limit");
    std::array<uint8_t, 4096> buffer;
    for (uint64_t offset = 0; offset < bytes; offset += buffer.size()) {
        const auto count = std::min<uint64_t>(bytes - offset, buffer.size());
        if (memory.read(address + offset, {buffer.data(), count}) != cpu::CopyResult::ok) return false;
    }
    return true;
}

// AnyPS5 7251c7a8 libc/src/{Strings,Formatting,FileAndHeap}.cpp and
// libkernel/File/src/Open.cpp. The local guest filesystem is read-only.
inline uint64_t extra_libc(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                           uint64_t stdout_address = 0) {
    if (nid == "5TjaJwkLWxE") return scoped_memcmp(memory, r.rdi, r.rsi, r.rdx) != 0; // bcmp
    if (nid == "GMpvxPFW924") // vprintf, length-only console
        return scoped_vsnprintf(memory, {.rdx = r.rdi, .rcx = r.rsi});
    if (nid == "tcVi5SivF7Q") return scoped_format(memory, r, FormatSource::direct); // sprintf
    if (nid == "rWSuTWY2JN0") { // vsnprintf_s(buffer, size, format, args)
        if (!r.rdi || !r.rsi || r.rsi > INT64_MAX) return UINT32_MAX;
        if (r.rdx && r.rcx) {
            try {
                return scoped_format(memory, r, FormatSource::secure_va_list);
            } catch (const GuestFormatConstraint&) {
                // FormatSecure clears the destination for a constraint violation.
            }
        }
        if (memory.write(r.rdi, std::array<uint8_t, 1>{}) != cpu::CopyResult::ok)
            throw std::runtime_error("fallback_format_write_denied");
        return UINT32_MAX;
    }
    if (nid == "MpxhMh8QFro") { // fwrite returns complete elements, never bytes.
        if (!r.rsi || !r.rdx || r.rdx > UINT64_MAX / r.rsi) return 0;
        if (!stdout_address || r.rcx != stdout_address) return 0;
        return console_readable(memory, r.rdi, r.rsi * r.rdx) ? r.rdx : 0;
    }
    if (nid == "4wSze92BhLI") { // sceKernelWrite returns signed 64-bit errors.
        const auto fd = uint32_t(r.rdi);
        if (fd != 1 && fd != 2) return 0xffffffff80020009ull; // EBADF
        return console_readable(memory, r.rsi, r.rdx) ? r.rdx : 0xffffffff8002000eull; // EFAULT
    }
    throw std::runtime_error("unsupported_extra_libc");
}
}
