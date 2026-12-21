#pragma once

#include "services/native_web.hpp"
#include <algorithm>

namespace ps5::services {
namespace web_detail {
// ps5rs 6122a08e libSceNpCppWebApi. Match the member offsets and exact
// return types in AnyPS5 7251c7a8 libSceNpCppWebApi/Export.cpp. Exclude
// vector-backed handles, which require separate owner bookkeeping.
enum class Access { copy, member, flag, u64, u32, pointer };
struct Field {
    std::string_view nid;
    Access access;
    uint16_t offset;
};

inline constexpr std::array<Field, 47> members{{
    {"xIKDGNGXNgE", Access::copy, 0},
    {"GX4DLMQ9488", Access::copy, 0},
    {"OV+MKKnbEYM", Access::copy, 0},
    {"+DSNphhYdd4", Access::copy, 0},
    {"jrb6hgpa4Cc", Access::copy, 0},
    {"7egFwiOMTt0", Access::copy, 0},
    {"+iXDFPESNGs", Access::copy, 0},
    {"INgczqD0H+w", Access::copy, 0},
    {"ObpPwWnpM8I", Access::copy, 0},
    {"Ovuffw32ExY", Access::copy, 0},
    {"VVi2+kwIbCc", Access::copy, 0},
    {"6P8utWRG8zc", Access::copy, 0},
    {"Lkx5W5Yh+4s", Access::copy, 0},
    {"x+jZ+7cfi9s", Access::copy, 0},
    {"BciGnJSuegU", Access::copy, 0},
    {"BWDILfRcisI", Access::copy, 0},
    {"LoAw3zk58OM", Access::copy, 0},
    {"KWwIUfLC-7k", Access::member, 0x28}, // getPersonalDetail
    {"+r0zCIliT6c", Access::member, 0x110}, // getMatchmaking
    {"+Ts4tkJjqS8", Access::flag, 0x40}, // personalDetailIsSet
    {"WCGKU7ZOFU4", Access::flag, 0xa9}, // getIsOfficiallyVerified
    {"1bf+c7ebx0A", Access::flag, 0x21}, // getInContext
    {"0jei2te6zqo", Access::flag, 0x58}, // middleNameIsSet
    {"tUT0r9LCo9g", Access::flag, 0x48}, // entriesIsSet
    {"YL67CqoAxos", Access::flag, 0xa8}, // endDateIsSet
    {"j1rSbhWbnmQ", Access::flag, 0xa0}, // releaseDateIsSet
    {"kBxwE4YfbIM", Access::flag, 0x1f8}, // skusIsSet
    {"91wv2313GMQ", Access::flag, 0x240}, // childrenIsSet
    {"LaelDFxAfXE", Access::flag, 0xc8}, // releaseDateIsSet
    {"zWkArFP1YQI", Access::flag, 0x220}, // skusIsSet
    {"z506+nKTUW4", Access::flag, 0xe8}, // IsSet
    {"bKzqp+Lj3YQ", Access::flag, 0x108}, // IsSet
    {"YDpM-vQ8XDI", Access::flag, 0x128}, // matchmakingIsSet
    {"Ih1gA1ynWjk", Access::flag, 0x1e0}, // IsSet
    {"C1-M65KwtjU", Access::flag, 0x200}, // IsSet
    {"+6Xo+7GdUGM", Access::flag, 0x30}, // getRestricted
    {"Uc5eSnk3dvE", Access::u64, 0x10}, // getAccountId
    {"Er5RROJCXYo", Access::u64, 0x10}, // getAccountId
    {"UsoNZ5gxEuo", Access::u64, 0x10}, // getAccountId
    {"PsX657reZeo", Access::u64, 0x10}, // getDataSize
    {"TDZC+Ww30ys", Access::u64, 0x40}, // getLastUpdatedDateTime
    {"xg9A5nBRkB0", Access::u32, 0x1c}, // getOnlineStatus
    {"zk7Es711EV8", Access::u32, 0x88}, // getRank
    {"U6kDY4BL1L4", Access::u32, 0x104}, // getOriginalPrice
    {"7QVVkqjdGc0", Access::u32, 0xd4}, // getPrice
    {"XCtf+23QT0k", Access::u32, 0xb4}, // getSlotId
    {"Is+nI7Hq9jU", Access::u32, 0x5c}, // getTotalDataStatusCount
}};

inline constexpr std::array<Field, 27> addresses{{
    {"mUft23Sr2KU", Access::pointer, 0x30}, // getTicketId
    {"GVNd-uYjLkE", Access::pointer, 0x60}, // getLastName
    {"FigcgjQNk-Y", Access::pointer, 0x10}, // getFirstName
    {"LYn6kxpm6SY", Access::pointer, 0x38}, // getMiddleName
    {"OLgCzPhsacA", Access::pointer, 0x88}, // getDisplayName
    {"JUBOIzusdEw", Access::pointer, 0x88}, // getEndDate
    {"CEx0bY57b0E", Access::pointer, 0xe0}, // getDisplayPrice
    {"JlJBrfJgt8E", Access::pointer, 0x130}, // getDescription
    {"SNT3Zpc+RwQ", Access::pointer, 0x60}, // getDisplayName
    {"KFxpWlaQ6tI", Access::pointer, 0x80}, // getReleaseDate
    {"ymJUCSROIpI", Access::pointer, 0x10}, // getId
    {"qf2I9BlKXis", Access::pointer, 0x1c0}, // getType
    {"RbvteD35X-8", Access::pointer, 0x30}, // getLabel
    {"CtPRd3LuB9U", Access::pointer, 0x158}, // getDescription
    {"BhaIhoxXkGk", Access::pointer, 0x88}, // getDisplayName
    {"jU2YUZ4YNvY", Access::pointer, 0xa8}, // getReleaseDate
    {"i+SjlS9hatI", Access::pointer, 0x38}, // getId
    {"ZZyQC5ZdhCc", Access::pointer, 0x1e8}, // getType
    {"q8iKymW1wQU", Access::pointer, 0x58}, // getLabel
    {"eAg1RVhw5wA", Access::pointer, 0x10}, // getSessionId
    {"vjw99oC+SaU", Access::pointer, 0x10}, // getSessionId
    {"XHnm54FAso4", Access::pointer, 0xd0},
    {"C8Ww8ZdVW1o", Access::pointer, 0xf0},
    {"fTmhvzraShY", Access::pointer, 0x10}, // getOfferId
    {"HjVPfi0omIY", Access::pointer, 0x1c8},
    {"zDTxL-Jz1iM", Access::pointer, 0x1e8},
    {"wZST0SYCWWc", Access::pointer, 0x20}, // getInfo
}};

template<size_t N>
constexpr auto field_nids(const std::array<Field, N>& fields) {
    std::array<std::string_view, N> ids{};
    for (size_t i = 0; i < N; ++i) ids[i] = fields[i].nid;
    return ids;
}

template<class T>
inline uint64_t read_scalar(cpu::GuestMemory& memory, uint64_t self, uint16_t offset) {
    std::array<uint8_t, sizeof(T)> raw;
    field(self, offset + raw.size() - 1);
    if (memory.read(self + offset, raw) != cpu::CopyResult::ok)
        throw std::runtime_error("native_web_member_unreadable");
    return std::bit_cast<T>(raw);
}
}

inline constexpr auto web_member_nids = web_detail::field_nids(web_detail::members);
inline constexpr auto web_address_nids = web_detail::field_nids(web_detail::addresses);

inline uint64_t scoped_web_members(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    using namespace web_detail;
    // Address-only getters return an interior guest pointer directly, with
    // no hidden output argument or guest memory dereference.
    const auto ptr = std::ranges::find(addresses, nid, &Field::nid);
    if (ptr != addresses.end()) return field(r.rdi, ptr->offset);
    const auto op = std::ranges::find(members, nid, &Field::nid);
    if (op == members.end()) throw std::runtime_error("unsupported_web_member_call");
    switch (op->access) {
    case Access::copy:
        // Void C1 copy constructors take destination then source. Unlike a
        // model field, the standalone 24-byte source has no presence flag.
        copy_member(memory, r.rdi, r.rsi, 0, false);
        return r.rax;
    case Access::member:
        // Nontrivial IntrusivePtr result. RDI is the return slot, RSI is this.
        return copy_member(memory, r.rdi, r.rsi, op->offset);
    case Access::flag: return present(memory, r.rdi, op->offset);
    case Access::u64: return read_scalar<uint64_t>(memory, r.rdi, op->offset);
    case Access::u32: return read_scalar<uint32_t>(memory, r.rdi, op->offset);
    case Access::pointer: break;
    }
    throw std::runtime_error("unsupported_web_member_call");
}
}
