#pragma once

#include "services/memory.hpp"
#include <array>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libc. AnyPS5 7251c7a8 libc/src/Process.cpp,
// exception/{Runtime,StandardExceptions,Unwind}.cpp. No guest continuation:
// preserve each reason without terminating the host or unwinding guest state.
inline constexpr std::string_view unwind_resume_nid = "f1zwJ3jAI2k";
inline constexpr std::array<std::string_view, 13> libc_stop_nids{
    "L1SBTkC+Cvw", "wZi5ly2guNw", "uMei1W9uyNo", "qdGFBoLVNKI", "XKRegsFpEpk",
    "qYhnoevd9bI", "DuW5ZqZv-70", unwind_resume_nid, "eT2UsmTewbU", "xcc6DTcL8QA",
    "MELi-cKqWq0", "tQIo+GIPklo", "ozMAr28BwSY"
};
inline constexpr std::array<std::string_view, 2> libc_extra_nids{"2gbcltk3swE", "fL3O02ypZFE"};

inline uint64_t scoped_libc_extra(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    // Strings.cpp: div returns two int32 fields packed in RAX, quotient first.
    if (nid == libc_extra_nids[0]) {
        const auto num = int32_t(r.rdi), den = int32_t(r.rsi);
        if (!den) throw std::runtime_error("libc_div_zero");
        if (den == -1) return 0u - uint32_t(num); // also covers INT_MIN
        return uint32_t(num / den) | (uint64_t(uint32_t(num % den)) << 32);
    }
    // Strings.cpp: guest wchar_t is a 16-bit unit, independent of host ABI.
    if (nid == libc_extra_nids[1]) {
        if (r.rdx > UINT64_MAX / 2) throw std::runtime_error("libc_wmemcpy_overflow");
        return guest_memcpy(memory, r.rdi, r.rsi, 2 * r.rdx);
    }
    constexpr std::array reasons{
        "guest_libc_abort", "guest_libc_immediate_exit", "guest_libc_exit", "guest_libc_quick_exit",
        "guest_libc_return_from_main", "guest_libc_terminate", "unsupported_libc_exception_raise",
        "unsupported_libc_unwind_resume", "unsupported_libc_bad_alloc", "unsupported_libc_bad_typeid",
        "unsupported_libc_bad_function_call", "unsupported_libc_length_error", "unsupported_libc_out_of_range"
    };
    static_assert(reasons.size() == libc_stop_nids.size());
    for (size_t i = 0; i < reasons.size(); ++i)
        if (nid == libc_stop_nids[i]) throw std::runtime_error(reasons[i]);
    throw std::runtime_error("unsupported_scoped_libc_extra");
}
}
