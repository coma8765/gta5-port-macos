#pragma once
#include "ps5/cpu.hpp"

#include <string_view>

namespace ps5::services {
// claimore22/ps5rs 6122a08e, data/stubs/by_library/libc.txt.
inline constexpr std::string_view wcslen_nid = "WkkeywLJcgU";
inline constexpr std::string_view iswctype_class_nid = "CyXs2l-1kNA";
inline constexpr std::string_view strlen_nid = "j4ViWNHEgww";
inline constexpr std::array scoped_wide_nids{wcslen_nid, iswctype_class_nid, strlen_nid};

// AnyPS5 7251c7a8 libc/src/RuneLocale.cpp, GuestRune::Type and _Iswctype.
// The underscored export takes a class index, not an iswctype bitmask.
inline bool scoped_ascii_class(uint32_t c, uint64_t type) {
    if (type > 13) throw std::runtime_error("unsupported_scoped_wide_class");
    // The guest C locale has zero class bits for 128..255 and no
    // extended rune ranges. Keep this independent of the host locale.
    if (c > 127) return false;
    const bool digit = c >= '0' && c <= '9';
    const bool lower = c >= 'a' && c <= 'z';
    const bool upper = c >= 'A' && c <= 'Z';
    const bool alpha = lower || upper;
    const bool graph = c > ' ' && c < 127;
    switch (type) {
    case 0: case 13: return false;
    case 1: return alpha || digit;
    case 2: return alpha;
    case 3: return c < ' ' || c == 127;
    case 4: return digit;
    case 5: return graph;
    case 6: return lower;
    case 7: return graph || c == ' ';
    case 8: return graph && !alpha && !digit;
    case 9: return c == ' ' || (c >= '\t' && c <= '\r');
    case 10: return upper;
    case 11: return digit || (lower && c <= 'f') || (upper && c <= 'F');
    case 12: return c == ' ' || c == '\t';
    default: throw std::runtime_error("unsupported_scoped_wide_class");
    }
}

inline uint64_t scoped_wide(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    if (nid == iswctype_class_nid) return scoped_ascii_class(uint32_t(r.rdi), r.rsi);
    const bool narrow = nid == strlen_nid;
    if (!narrow && nid != wcslen_nid) throw std::runtime_error("unsupported_scoped_wide");
    // AnyPS5 libc/src/Strings.cpp counts bytes for strlen and char16_t
    // units for wcslen. Never read past the terminator.
    const uint64_t width = narrow ? 1 : 2;
    // Bound the byte scan by fallback_libc's binary budget, including NUL.
    const uint64_t limit = narrow ? (1u << 20) : 4096u;
    if (narrow && r.rdi) {
        if (const auto length = memory.scan_zero(r.rdi, limit)) {
            if (*length >= limit) throw std::runtime_error("scoped_strlen_unterminated");
            return *length;
        }
    }
    for (uint64_t i = 0; i < limit; ++i) {
        std::array<uint8_t, 2> unit{};
        if (!r.rdi || r.rdi > UINT64_MAX - width * i - (width - 1) ||
            memory.read(r.rdi + width * i, std::span(unit).first(width)) != cpu::CopyResult::ok)
            throw std::runtime_error(narrow ? "scoped_strlen_read_denied" : "scoped_wcslen_read_denied");
        if (!unit[0] && !unit[1]) return i;
    }
    throw std::runtime_error(narrow ? "scoped_strlen_unterminated" : "scoped_wcslen_unterminated");
}
}
