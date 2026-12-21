#pragma once

#include "services/scoped_web_members.hpp"

namespace ps5::services {
namespace web_detail {
// ps5rs 6122a08e libSceNpCppWebApi. AnyPS5 7251c7a8 include/Api.hpp
// and Export.cpp:52-96, 1932, 2309-2316, 2575-2583, 2634, 3403-3448.
// CommonIterator::element and CommonBinary::buffer have the same offset.
enum class Extra {
    increment, different, element, transaction, finish, start, response, headers,
    profile_id, entry_id, session_id, score, account, object_id, size, buffer, string_ctor
};
struct ExtraCall { std::string_view nid; Extra op; };
inline constexpr std::array<ExtraCall, 53> extra_calls{{
    {"iPfI2v+oYnQ", Extra::increment},
    {"-t8eK4WxVIo", Extra::increment},
    {"WGKQ359T744", Extra::increment},
    {"x9yyuiVwzEI", Extra::increment},
    {"jfpSx14AeLc", Extra::increment},
    {"AgppqW8HRso", Extra::increment},
    {"SR3BKonD8yk", Extra::increment},
    {"T9OhZwk3U8o", Extra::different},
    {"KpTVnt-DHo8", Extra::different},
    {"JYa01KuMqhA", Extra::different},
    {"Oc72WHTKrL4", Extra::different},
    {"ZN-glpk0Rug", Extra::different},
    {"Ijml4LILSRE", Extra::different},
    {"+gSMGXHgrPU", Extra::different},
    {"xfmGwgBnPp8", Extra::element},
    {"edOjjRsxL1o", Extra::element},
    {"qnvk932UxYg", Extra::element},
    {"b5FjZYVE1n8", Extra::element},
    {"cqOxjL0ZfFA", Extra::element},
    {"aAhEBX7gDUE", Extra::element},
    {"epwr+cBCIFs", Extra::element},
    {"G3h-NDHnyW4", Extra::transaction},
    {"Fxxr5lYBfl4", Extra::transaction},
    {"mQfTgWuG0FA", Extra::finish},
    {"e0oVUnvqg38", Extra::finish},
    {"GMSN1x4y+cs", Extra::finish},
    {"Mnp3qDir4NU", Extra::finish},
    {"OfSm8N8i+XA", Extra::finish},
    {"vLpNFjC9lc4", Extra::finish},
    {"Xq-kDNoE6tQ", Extra::finish},
    {"9uCGe-uPU+g", Extra::finish},
    {"VXm5RXt+uJ0", Extra::finish},
    {"jyqje3VCc2o", Extra::finish},
    {"CEWIEloY-0Q", Extra::finish},
    {"ogc2cNOobW8", Extra::finish},
    {"w4K4nTYwhVE", Extra::finish},
    {"8EuesH8mP8c", Extra::finish},
    {"nmz5JYKcMfY", Extra::finish},
    {"UPhP7g1EWsI", Extra::finish},
    {"q+50oeoRpnY", Extra::finish},
    {"g2dEqFnhFuw", Extra::start},
    {"0f5+eBcgB14", Extra::response},
    {"VekcO4txY-Q", Extra::headers},
    {"N2xzUyENlCU", Extra::profile_id},
    {"SUOUmSmPy5E", Extra::entry_id},
    {"7Qq+PAPNTUM", Extra::session_id},
    {"el-GlhDBtNc", Extra::session_id},
    {"+631th1Z4DU", Extra::score},
    {"sW6h+-un80k", Extra::account},
    {"ZwjmbSr4Cxc", Extra::object_id},
    {"PGbdeeOVRRU", Extra::size},
    {"g9FmpQw2M-U", Extra::buffer},
    {"9y9YsMBbUq0", Extra::string_ctor},
}};
}

inline constexpr auto web_extra_nids = [] {
    std::array<std::string_view, web_detail::extra_calls.size()> ids{};
    for (size_t i = 0; i < ids.size(); ++i) ids[i] = web_detail::extra_calls[i].nid;
    return ids;
}();

inline uint64_t scoped_web_extras(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    using namespace web_detail;
    const auto it = std::ranges::find(extra_calls, nid, &ExtraCall::nid);
    if (it == extra_calls.end()) throw std::runtime_error("unsupported_web_extra_call");
    const auto self = r.rdi;
    auto load = [&](uint64_t address, std::span<uint8_t> data) {
        field(address, data.size() - 1);
        if (memory.read(address, data) != cpu::CopyResult::ok)
            throw std::runtime_error("native_web_member_unreadable");
    };
    auto store = [&](uint64_t address, std::span<const uint8_t> data) {
        field(address, data.size() - 1);
        if (memory.write(address, data) != cpu::CopyResult::ok)
            throw std::runtime_error("native_web_output_denied");
    };
    constexpr uint32_t not_started = 0x80553508;
    switch (it->op) {
    case Extra::increment: {
        // Prefix ++ advances a guest pointer by one IntrusivePtr.
        const auto element = read_scalar<uint64_t>(memory, self, 8);
        if (element > UINT64_MAX - 24) throw std::runtime_error("native_web_iterator_overflow");
        store(self + 8, std::bit_cast<std::array<uint8_t, 8>>(element + 24));
        return self;
    }
    case Extra::different:
        return read_scalar<uint64_t>(memory, self, 8) != read_scalar<uint64_t>(memory, r.rsi, 8);
    case Extra::element:
    case Extra::buffer:
        return read_scalar<uint64_t>(memory, self, 8);
    case Extra::transaction:
        store(self, std::array<uint8_t, 16>{});
        return r.rax;
    case Extra::start:
        if (!r.rsi) return 0x80553503; // invalid argument
        if (!read_scalar<uint64_t>(memory, r.rsi, 0)) return 0x80553502; // uninitialized
        return 0x80552907; // offline, not signed in
    case Extra::headers:
        if (read_scalar<uint64_t>(memory, self, 0)) (void)read_scalar<uint64_t>(memory, self, 8);
        [[fallthrough]];
    case Extra::finish:
    case Extra::response:
        return not_started; // these specializations have no online result
    case Extra::profile_id:
    case Extra::entry_id:
    case Extra::session_id: {
        // SysV hidden result slot RDI precedes this in RSI. The leaderboard
        // entry stores this field unaligned. Copy exactly 20 bytes.
        const auto offset = it->op == Extra::profile_id ? 0x10 : it->op == Extra::entry_id ? 0x69 : 0x18;
        std::array<uint8_t, 20> id;
        const auto src = field(r.rsi, offset);
        field(src, id.size()-1);
        field(self, id.size()-1);
        if (self <= src + (id.size()-1) && src <= self + (id.size()-1))
            throw std::runtime_error("native_web_invalid_output");
        load(src, id);
        store(self, id);
        return self;
    }
    case Extra::score: return read_scalar<uint64_t>(memory, self, 0x90);
    case Extra::size:
    case Extra::account:
        return read_scalar<uint64_t>(memory, self, 0x10);
    case Extra::object_id: return field(self, 0x70);
    case Extra::string_ctor: {
        // Keep the four padding bytes between the refcount and pointer.
        field(self, 31);
        auto bytes = std::bit_cast<std::array<uint8_t, 32>>(std::array<uint64_t, 4>{0, 0, 0, r.rsi});
        load(self + 4, std::span(bytes).subspan(4, 4));
        store(self, bytes);
        return r.rax;
    }
    }
    throw std::runtime_error("unsupported_web_extra_call");
}
}
