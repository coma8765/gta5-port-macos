#pragma once

#include "services/scoped_memory.hpp"
#include "services/scoped_system_extra.hpp"
#include "services/scoped_vsnprintf.hpp"

#include <cerrno>
#include <cmath>
#include <map>

namespace ps5::services {
// ps5rs 6122a08e, libc.txt. SysV AMD64, libc module 0x101, library 1.
inline constexpr std::string_view udivti3_nid = "802pFCwC9w0";
inline constexpr std::array<std::string_view, 25> libc_core_nids{
    "h8GwqPFbu6I", // memset_s
    "g7zzzLDYGw0", // strdup
    "-kU6bB4M-+k", // strspn
    "3BytPOQgVKc", // snprintf_s
    "RBcs3uut1TA", // strerror_r
    "DbEnA+MnVIw", // _Towctrans
    "VUzjXknPPBs", // mbstowcs
    "v7S7LhP2OJc", // wcstombs
    "V02oFv+-JzA", // __isinf
    "b-xTWRgI1qw", // _Dtest
    udivti3_nid,
    "iz2shAGFIxc", // hypotf
    "owKuegZU4ew", // logb
    "h+J60RRlfnk", // nextafter
    "KGKBeVcqJjc", // scalbn
    "SAd0Z3wKwLA", // tanhf
    "+KSnjvZ0NMc", // srand48
    "5IpoNfxu84U", // lrand48
    reallocalign_nid, posix_memalign_nid, malloc_stats_fast_nid,
    "-hn1tcVHq5Q", // sceLibcMspaceCreate
    "W6SiVSiCDtI", // sceLibcMspaceDestroy
    "mfHdJTIvhuo", // sceLibcMspaceMallocStats
    "k04jLXu3+Ic"  // sceLibcMspaceMallocStatsFast
};

class ScopedLibcCore {
    using Memory = cpu::GuestMemory;
    using Regs = cpu::Registers;
    static constexpr size_t limit = 1u << 20;
    uint64_t seed = 0x330e; // Session-owned. The paused service owner serializes all callers.

    // Local to the paused session. A direct mapping or a replacement allocator
    // does not register an mspace. Only libc's create/destroy calls do that.
    std::map<uint64_t, uint64_t> mspaces; // handle (base) -> byte count

    static void error(Memory& m, uint64_t slot, uint32_t value) {
        if (!scoped_io::put(m, slot, value)) throw std::runtime_error("scoped_errno_write_denied");
    }
    static bool allowed(const Heap& heap, uint64_t p, size_t n) {
        return p && (!n || (n - 1 <= UINT64_MAX - p && (!heap.overlaps_arena(p, n) || heap.contains(p, n))));
    }
    static void output(Memory& m, const Heap& heap, uint64_t p, std::span<const uint8_t> bytes) {
        if (!bytes.empty() && (!allowed(heap, p, bytes.size()) || m.write(p, bytes) != cpu::CopyResult::ok))
            throw std::runtime_error("libc_core_write_denied");
    }
    template<class T = uint8_t>
    static T input(Memory& m, const Heap& heap, uint64_t p, size_t offset) {
        if (offset >= limit) throw std::runtime_error("libc_string_limit");
        T x;
        if (!allowed(heap, p, offset + sizeof(x)) || !scoped_io::get(m, p + offset, x))
            throw std::runtime_error("libc_core_read_denied");
        return x;
    }
    // AnyPS5 7251c7a8 libc/src/{Multibyte,WideConversion}.cpp. Each guest
    // wchar_t is a single 16-bit unit. Neither direction uses the host locale.
    static uint64_t convert(Memory& m, const Heap& heap, const Regs& r, uint64_t slot, bool to_wide) {
        if (to_wide && !r.rsi) return 0;
        std::vector<uint8_t> bytes;
        size_t pos = 0;
        auto room = [&] { return !r.rdi || bytes.size() / (to_wide ? 2 : 1) < r.rdx; };
        auto invalid = [&] {
            if (r.rdi) output(m, heap, r.rdi, bytes);
            error(m, slot, 86); // EILSEQ
            return UINT64_MAX;
        };
        size_t count = 0;
        while (room()) {
            if (to_wide) {
                const auto first = input(m, heap, r.rsi, pos++);
                if ((first >= 0x80 && first < 0xc0) || first >= 0xf0) return invalid();
                int tails = first < 0x80 ? 0 : first < 0xe0 ? 1 : 2;
                uint16_t unit = first & (tails == 0 ? 0x7f : tails == 1 ? 0x1f : 0xf);
                while (tails--) {
                    const auto c = input(m, heap, r.rsi, pos++);
                    if ((c & 0xc0) != 0x80) return invalid();
                    unit = (unit << 6) | (c & 63);
                }
                bytes.push_back(uint8_t(unit));
                bytes.push_back(uint8_t(unit >> 8));
                if (!unit) break;
                ++count;
            } else {
                const auto unit = input<uint16_t>(m, heap, r.rsi, pos);
                pos += 2;
                if (!unit) { bytes.push_back(0); break; }
                if (unit >= 2048) bytes.push_back(0xe0 | (unit >> 12));
                if (unit >= 128 && room()) bytes.push_back((unit >= 2048 ? 0x80 : 0xc0) | ((unit >> 6) & 63));
                if (room()) bytes.push_back(unit < 128 ? unit : 0x80 | (unit & 63));
                count = bytes.size();
            }
        }
        if (r.rdi) output(m, heap, r.rdi, bytes);
        return count;
    }

    // Guest errno numbers and wording are independent of the macOS locale.
    // AnyPS5 7251c7a8 libc/src/Errors.cpp. Do not expose host error messages.
    static uint64_t describe(Memory& m, const Heap& heap, const Regs& r) {
        if (r.rdx < 23) return 34;
        if (r.rdx > limit) throw std::runtime_error("libc_string_limit");
        static constexpr std::string_view names[]{
            "No error", "Operation not permitted", "No such file or directory", "No such process",
            "Interrupted system call", "Input/output error", "Device not configured", "Argument list too long",
            "Exec format error", "Bad file descriptor", "No child processes", "Resource deadlock avoided",
            "Cannot allocate memory", "Permission denied", "Bad address", "Block device required", "Device busy",
            "File exists", "Cross-device link", "Operation not supported by device", "Not a directory",
            "Is a directory", "Invalid argument", "Too many open files in system", "Too many open files",
            "Inappropriate ioctl for device", "Text file busy", "File too large", "No space left on device",
            "Illegal seek", "Read-only filesystem", "Too many links", "Broken pipe", "Numerical argument out of domain",
            "Result too large", "Resource temporarily unavailable", "Operation now in progress",
            "Operation already in progress", "Socket operation on non-socket", "Destination address required",
            "Message too long", "Protocol wrong type for socket", "Protocol not available", "Protocol not supported",
            "Socket type not supported", "Operation not supported", "Protocol family not supported",
            "Address family not supported by protocol family", "Address already in use", "Can't assign requested address",
            "Network is down", "Network is unreachable", "Network dropped connection on reset",
            "Software caused connection abort", "Connection reset by peer", "No buffer space available",
            "Socket is already connected", "Socket is not connected", "Can't send after socket shutdown",
            "Too many references: can't splice", "Operation timed out", "Connection refused",
            "Too many levels of symbolic links", "File name too long", "Host is down", "No route to host",
            "Directory not empty", "Too many processes", "Too many users", "Disc quota exceeded", "Stale NFS file handle",
            "Too many levels of remote in path", "RPC struct is bad", "RPC version wrong", "RPC prog. not avail",
            "Program version wrong", "Bad procedure for program", "No locks available", "Function not implemented",
            "Inappropriate file type or format", "Authentication error", "Need authenticator", "Identifier removed",
            "No message of desired type", "Value too large to be stored in data type", "Operation canceled",
            "Illegal byte sequence", "Attribute not found", "Programming error", "Bad message", "Multihop attempted",
            "Link has been severed", "Protocol error", "Capabilities insufficient", "Not permitted in capability mode"
        };
        static_assert(std::size(names) == 95);
        std::vector<uint8_t> bytes(r.rdx);
        const auto code = uint32_t(r.rdi);
        std::string_view text;
        switch (code) {
        case 107: text = "State not recoverable"; break;
        case 108: text = "Owner dead"; break;
        case 152: text = "File positioning error"; break;
        case 1040: text = "No message available"; break;
        case 1050: text = "No stream resources"; break;
        case 1051: text = "Not a stream"; break;
        case 1062: text = "Other"; break;
        case 1074: text = "Stream timeout"; break;
        default:
            if (code < std::size(names)) text = names[code];
            else std::snprintf(reinterpret_cast<char*>(bytes.data()), bytes.size(), "error_code=0x%08x", code);
        }
        if (!text.empty()) std::copy_n(text.data(), std::min(text.size(), bytes.size() - 1), bytes.data());
        output(m, heap, r.rsi, bytes);
        return 0;
    }

    // AnyPS5 7251c7a8 libc/src/{ApplicationHeap,FileAndHeap,GuestHeap}.cpp.
    // The default heap rejects overflowing requests without changing errno.
    // A regular exhaustion returns ENOMEM to POSIX and writes EINVAL to errno.
    static uint64_t allocate(Memory& m, Heap& heap, const Regs& r, uint64_t slot, bool posix) {
        const auto align = posix ? r.rsi : r.rdx;
        const auto size = posix ? r.rdx : r.rsi;
        if (posix && (!r.rdi || align < 8 || !std::has_single_bit(align))) return 22;
        if (align >= (1ull << 63)) return posix ? 12 : 0;
        const auto rounded = std::bit_ceil(std::max<uint64_t>(32, align));
        if (size > UINT64_MAX - (align <= 32 ? 0x1008f : rounded + 0x100af)) return posix ? 12 : 0;
        const auto p = posix ? heap.candidate(size, rounded) : heap.prepare_realloc(m, r.rdi, size, rounded);
        if (!p) {
            error(m, slot, 22);
            return posix ? 12 : 0;
        }
        if (posix) output(m, heap, r.rdi, std::bit_cast<std::array<uint8_t, 8>>(p));
        heap.publish(p, size); // Both forms return storage released with ordinary free.
        if (!posix) heap.free(r.rdi);
        return posix ? 0 : p;
    }

    // AnyPS5 7251c7a8 libc/src/Mspace.cpp. The opaque handle is never
    // dereferenced. Each arena needs a 64-byte header and two 16-byte granules.
    static bool valid_mspace(uint64_t base, uint64_t size) {
        return base && !(base & 15) && size >= 96 && size <= UINT64_MAX - base;
    }
    bool can_create(uint64_t base, uint64_t size) const {
        if (!valid_mspace(base, size)) return false;
        auto next = mspaces.lower_bound(base);
        if (next != mspaces.end() && next->first < base + size) return false;
        if (next == mspaces.begin()) return true;
        const auto& [start, bytes] = *std::prev(next);
        return start + bytes <= base;
    }

public:
    template<class A> void checkpoint(A& ar) {
        ar(seed, mspaces);
        if (!ar.loading()) return;
        uint64_t end = 0;
        for (const auto& [base, bytes] : mspaces) {
            if (!valid_mspace(base, bytes) || base < end)
                throw std::runtime_error("checkpoint_libc_mspace");
            end = base + bytes;
        }
    }

    // Validate libc wrapper arguments before forwarding to an application allocator.
    static std::optional<uint64_t> callback_error(std::string_view nid, Memory& m, const Regs& r, uint64_t slot) {
        if (nid == posix_memalign_nid) {
            if (!r.rdi || r.rsi < 8 || !std::has_single_bit(r.rsi)) return 22;
            if (!scoped_io::writable<uint64_t>(m, r.rdi)) throw std::runtime_error("libc_core_write_denied");
        } else if (nid == reallocalign_nid) {
            if (!r.rsi && r.rdi) throw std::runtime_error("unsupported_guest_reallocalign_free");
            if (!std::has_single_bit(r.rdx)) { error(m, slot, 22); return 0; }
        }
        return std::nullopt;
    }

    uint64_t dispatch(std::string_view nid, cpu::Engine& engine, unsigned thread, const Regs& r,
                      Heap& heap, uint64_t slot, bool custom_allocator) {
        const auto& [fill, dup, span, print, message, transform, wide, narrow, inf, classify, divide,
                     hyp, exponent, next, scale, tangent, reseed, random, realign, posix, stats,
                     create, destroy, mstats, mfast] = libc_core_nids;
        auto& m = engine.memory();
        if (nid == fill) {
            // Strings.cpp:1061. A constraint violation leaves the destination untouched.
            if (!r.rdi || r.rsi > UINT64_MAX / 8 || r.rcx > r.rsi) return 34;
            scoped_memory(memset_nid, heap, m, {.rdi=r.rdi, .rsi=r.rdx, .rdx=r.rcx});
            return 0;
        }
        if (nid == dup) {
            if (custom_allocator) throw std::runtime_error("unsupported_strdup_guest_allocator");
            if (!r.rdi) { error(m, slot, 22); return 0; }
            std::vector<uint8_t> s;
            do {
                uint8_t c{};
                if (s.size() == limit) throw std::runtime_error("libc_string_limit");
                if (!allowed(heap, r.rdi, s.size()+1) || !scoped_io::get(m, r.rdi+s.size(), c)) {
                    error(m, slot, 14);
                    return 0;
                }
                s.push_back(c);
            } while (s.back());
            const auto p = heap.candidate(s.size());
            if (!p) { error(m, slot, 12); return 0; }
            if (m.write(p, s) != cpu::CopyResult::ok) throw std::runtime_error("libc_core_write_denied");
            heap.publish(p, s.size());
            return p;
        }
        if (nid == span) {
            std::array<bool, 256> accepted{};
            for (size_t i=0; auto c = input(m, heap, r.rsi, i); ++i) accepted[c] = true;
            size_t n = 0;
            while (accepted[input(m, heap, r.rdi, n)]) ++n;
            return n;
        }
        if (nid == print) return scoped_secure_snprintf(m, r, FormatSource::secure_bounded_direct);
        if (nid == message) return describe(m, heap, r);
        if (nid == transform) {
            const auto c = uint32_t(r.rdi);
            if (r.rsi == 1) return c >= 'A' && c <= 'Z' ? c + 32 : c;
            if (r.rsi == 2) return c >= 'a' && c <= 'z' ? c - 32 : c;
            error(m, slot, 22);
            return c;
        }
        if (nid == wide || nid == narrow) return convert(m, heap, r, slot, nid == wide);
        if (nid == inf) return (std::bit_cast<uint64_t>(engine.double_arg(thread)) & INT64_MAX) == 0x7ff0000000000000ull;
        if (nid == classify) {
            const auto bits = input<uint64_t>(m, heap, r.rdi, 0) & INT64_MAX;
            if (!bits) return 0;
            if (bits < (1ull << 52)) return uint32_t(-2);
            if (bits < 0x7ff0000000000000ull) return uint32_t(-1);
            return bits == 0x7ff0000000000000ull ? 1 : 2;
        }
        if (nid == divide) {
            using Word = unsigned __int128;
            const auto divisor = (Word(r.rcx) << 64) | r.rdx;
            if (!divisor) throw std::runtime_error("libc_div_zero");
            const auto quotient = ((Word(r.rsi) << 64) | r.rdi) / divisor;
            // The service stub moves the caller-saved scratch into RDX before RET.
            engine.set_r11(thread, uint64_t(quotient >> 64));
            return uint64_t(quotient);
        }
        if (nid == hyp || nid == tangent) {
            const auto [x, y] = engine.scalar_args(thread);
            const int saved = errno;
            const float result = nid == hyp ? std::hypot(x, y) : std::tanh(x);
            errno = saved;
            engine.set_scalar_result(thread, result);
            return r.rax;
        }
        if (nid == scale || nid == next || nid == exponent) {
            const auto x = engine.double_arg(thread);
            const int saved = errno;
            const auto result = nid == scale ? std::scalbn(x, int32_t(r.rdi)) :
                                nid == next ? std::nextafter(x, engine.double_arg(thread, 1)) : std::logb(x);
            errno = saved;
            engine.set_double_result(thread, result);
            return r.rax;
        }
        if (nid == reseed) {
            seed = (uint64_t(uint32_t(r.rdi)) << 16) | 0x330e;
            return r.rax;
        }
        if (nid == random) {
            seed = (seed * 0x5deece66dull + 11) & 0xffffffffffffull;
            return seed >> 17;
        }
        if (nid == create) {
            if ((uint32_t(r.rcx) & ~5u) || !can_create(r.rsi, r.rdx)) {
                error(m, slot, 22);
                return 0;
            }
            mspaces.emplace(r.rsi, r.rdx);
            return r.rsi;
        }
        if (nid == destroy) {
            if (mspaces.erase(r.rdi)) return 0;
            error(m, slot, 22);
            return UINT32_MAX;
        }
        if (nid == mstats || nid == mfast) {
            // FillStats returns EINVAL directly and leaves errno untouched.
            if (!r.rsi || input<uint16_t>(m, heap, r.rsi, 0) < 40) return 22;
            const auto arena = mspaces.find(r.rdi);
            if (arena == mspaces.end()) return 22;
            // No mspace allocation APIs are offered yet. Registered arenas
            // are empty, independent of the process heap's usage counters.
            const auto size = arena->second;
            const std::array<uint64_t, 4> values{size, size, 0, 0};
            if (!allowed(heap, r.rsi, 40) || !scoped_io::put(m, r.rsi + 8, values))
                throw std::runtime_error("libc_core_write_denied");
            return 0;
        }
        if (nid == posix || nid == realign || nid == stats) {
            if (custom_allocator) throw std::runtime_error("missing_guest_allocator_callback");
            if (nid != stats) return allocate(m, heap, r, slot, nid == posix);
            // MallocManagedSize v1. Preserve the caller's size, version and reserved field.
            if (input<uint32_t>(m, heap, r.rdi, 0) != 0x10028) return 1;
            const std::array values{heap.mapped_size(), heap.mapped_size(), heap.peak_in_use(), heap.in_use()};
            if (!allowed(heap, r.rdi, 40) || !scoped_io::put(m, r.rdi + 8, values))
                throw std::runtime_error("libc_core_write_denied");
            return 0;
        }
        throw std::runtime_error("unsupported_libc_core");
    }
};
}
