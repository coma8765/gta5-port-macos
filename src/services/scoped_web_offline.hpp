#pragma once

#include "services/scoped_web_members.hpp"

namespace ps5::services {
// Explicit OFFLINE STUBS. Only exact empty bodies or literal integer zero
// from AnyPS5 7251c7a8 libSceNpCppWebApi/Export.cpp. No freeing, callback,
// object assignments or reference count updates exist in these wrappers.
// ps5rs 6122a08e NIDs. Comments give source lines for the grouped signatures.
inline constexpr std::array<std::string_view, 2> web_noop_nids{
    // void APS5_VABI fn(void* self)
    "3bjEFf8OhTs", "8-9Y4oS+OuE", // 3430, 3416
};
inline constexpr std::array<std::string_view, 79> web_constant_nids{
    // int APS5_VABI fn(void* self)
    "hH9TSsVNT74", "Eze5Qz4pO6A", "PBrdYjoh-nU", "kOaUt01Wmr8", // 644, 649, 654, 664
    "K7iNFNfeBN4", "fSHQFh1yyzw", "pDUQVO32lZY", "XtFyTKi22Sc", // 702, 760, 3692, 497
    "4TGeM5jD7x0", "tFe964qzGEM", "4C7We-mJFQI", "Pb8eru9c+lw", // 587, 3545, 6357, 6375
    "iWRQ8ANp-gc", "oBcQL9+IY8U", "TnqhMyvzjHk", "Ki0MvF8XNCk", // 6393, 6411, 6429, 3845
    "40BxQHhkVGI", "LUvjGNEPg2Y", "-QRPOVJU4aU", "EPzYWmAKBJ0", // 2762, 2956, 2733, 3757
    "HidVSBhMHPM", "AqY6riP-PjM", "RZYvTMuqmhw", "GQLXi2KQaXk", // 3798, 1375, 1380, 1394
    "-KwWzv43lB8", "R6ZajxSYd8E", "0UNp2Ey5bw4", "jisqpUJlaPA", // 1409, 1427, 1181, 1462
    "a4q15LI1a4E", "egm8uuznnW4", "yj9KGoSd8E8", "kaAYYbwFoAg", // 3616, 4019, 6547, 6561
    "75Hbvij1fk8", "5UV12de1fGo", "5F7D2WLcblc", "pq7sFJ6E6Sg", // 4061, 5962, 1596, 1606
    "Xb+6t+80cjc", "WvzIMvjCp0g", "3c1SP6vjqcs", "qMYMahQKgPQ", // 6587, 6601, 4163, 3207
    "2eoKrZYhFTw", "WmWLkS27FxE", "t8-zRyLWOXE", "E0CTYxeKBnw", // 6623, 4675, 3233, 4089
    "8KfpQloQjDs", "zrEp8lu3vAI", "smwAAHq-Q-o", "J4vXbYykW8M", // 6686, 3276, 6261, 4130
    "7IgV8DBuzJQ", "VKEtFC3W-TI", "M1LnjRscx-w", "lyDzpTI5dWM", // 1808, 5795, 3281, 5821
    "c3J9K9XbQqE", "4g9GjN7SKoM", "qFz8fbyj0Z0", "kpbW7Dr44Gc", // 3286, 7224, 7229, 1893
    "IAkGC4cv3zs", // 1898
    // int APS5_VABI fn()
    "58HnTZbC0+k", "-NWoybNRyYQ", "q0CBI7DJ0X8", "o7Rj82lRZ98", // 5958, 5923, 6236, 6232
    "LbfXIdP82pI", "GxDlxgJNRIg", "Zpt2xfyeRMU", "c3rtINcNDaw", // 6344, 3786, 6434, 6438
    "8MExInxqXhE", "3xoP69U8NGs", "bZGh0ikos7A", "cVSUblwHP90", // 3745, 3720, 6454, 6462
    "fI-bJo6WlXU", "kSYZo64APPs", "lA2Lycz6ugQ", "uPBxGgP0xcM", // 3126, 6482, 6502, 6506
    "mHtHPNmc+2M", "6gBvZEOI9hM", "+W7fL6PWOhw", "FywKncPHxLc", // 6518, 6522, 3708, 6036
    "0oIoKcDA0Fw", // 1885
    // int APS5_VABI fn(void* self, int serviceLabel)
    "EJAOHYWUki4", // 3524
};

namespace web_detail {
enum class Query { begin, end, element, size, atomic_id, has_id, string };
struct QueryCall { std::string_view nid; Query query; };
inline constexpr std::array<QueryCall, 28> queries{{
    {"NqoGDM7dSPs", Query::begin},
    {"t84AiYnMwPg", Query::begin},
    {"rdEN7D3ZN1E", Query::begin},
    {"NA46RXga9OQ", Query::begin},
    {"zjqTmP0ST9A", Query::begin},
    {"t4-KJiSB1hA", Query::begin},
    {"RvH9AZ5rCkQ", Query::begin},
    {"wS6DC0qTbqk", Query::end},
    {"hMxydTJQ670", Query::end},
    {"ptE7eJxWp0c", Query::end},
    {"vrZgN7nMcGM", Query::end},
    {"b7leY-LNVnI", Query::end},
    {"WI0pT1qPXvI", Query::end},
    {"n1yCLMxpseQ", Query::end},
    {"MCAsOwSWmdk", Query::element},
    {"ZL5Znq6YsMY", Query::element},
    {"VhcO5ZV4APE", Query::element},
    {"7yXITS65REs", Query::element},
    {"Rfm9T4Fhns0", Query::size},
    {"bvfjdByaA6Q", Query::size},
    {"CZbH3YP7JV4", Query::size},
    {"ReOTBNjACr0", Query::size},
    {"TSoQhYKyq5g", Query::size},
    {"9dRg+ERq5hI", Query::size},
    {"+ljJoKsr054", Query::size},
    {"3nl2tr-OsCI", Query::atomic_id},
    {"UQzg1PX27Q8", Query::has_id},
    {"dVCh5JiPsSY", Query::string},
}};

struct VectorView {
    uint64_t first{}, count{}, body{};
};

// Export.cpp HostVectorBody, HostVectorSize and VectorIteratorElement.
// No registered host handles exist in this scoped profile. Use the direct
// guest body, a null-deleter handle pointing at a tagged guest body, or
// the native first/last representation. No host pointers or callbacks.
inline VectorView vector_view(cpu::GuestMemory& memory, uint64_t self) {
    if (!self) return {};
    constexpr uint64_t magic = 0x434e507056656342ULL;
    constexpr auto invalid = "invalid_web_vector";
    auto word = [&](uint64_t address, uint16_t offset) {
        return read_scalar<uint64_t>(memory, address, offset);
    };
    VectorView v;
    const auto head = word(self, 0);
    if (head == magic) v.body = self;
    else if (!head) return {};
    else if (!word(self, 8)) {
        if (word(head, 0) != magic) throw std::runtime_error(invalid);
        v.body = head;
    }
    if (v.body) {
        if (read_scalar<uint32_t>(memory, v.body, 0x34) != 1)
            throw std::runtime_error(invalid);
        v.first = word(v.body, 0x38);
        v.count = word(v.body, 0x40);
        const auto capacity = word(v.body, 0x48);
        if (capacity < v.count || (capacity && !v.first) || capacity > (UINT64_MAX - v.first) / 24)
            throw std::runtime_error(invalid);
    } else {
        v.first = head;
        const auto last = word(self, 16);
        if (last < head || (last - head) % 24) throw std::runtime_error(invalid);
        v.count = (last - head) / 24;
    }
    if (v.first % 8 || v.count > 65536) throw std::runtime_error(invalid);
    return v;
}
}

inline constexpr auto web_query_nids = [] {
    std::array<std::string_view, web_detail::queries.size()> nids{};
    for (size_t i = 0; i < nids.size(); ++i) nids[i] = web_detail::queries[i].nid;
    return nids;
}();

// Export.cpp:1504-1512, 8152. Supply a stable zero byte in a guest read-only
// page for empty strings. Returning a host string address would be invalid.
template<uint64_t EmptyString = 0>
inline uint64_t scoped_web_offline(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    using namespace web_detail;
    if (std::ranges::find(web_noop_nids, nid) != web_noop_nids.end()) return r.rax;
    if (std::ranges::find(web_constant_nids, nid) != web_constant_nids.end()) return 0;
    const auto it = std::ranges::find(queries, nid, &QueryCall::nid);
    if (it == queries.end()) throw std::runtime_error("unsupported_web_offline_call");
    const auto op = it->query;
    if (op == Query::atomic_id || op == Query::has_id || op == Query::string) {
        const auto p = read_scalar<uint64_t>(memory, r.rdi, op == Query::string ? 8 : 16);
        if (op == Query::has_id) return p && present(memory, p, 32);
        if (p) return p;
        if (!EmptyString || read_scalar<uint8_t>(memory, EmptyString, 0))
            throw std::runtime_error("invalid_web_empty_string");
        return EmptyString;
    }

    const bool iterator = op == Query::begin || op == Query::end;
    const auto self = iterator ? r.rsi : r.rdi;
    const auto v = vector_view(memory, self);
    if (op == Query::size) return v.count;
    if (op == Query::element) {
        if (r.rsi >= v.count) throw std::runtime_error("web_vector_index_out_of_range");
        const uint64_t address = v.first + 24 * r.rsi;
        std::array<uint8_t, 24> probe;
        if (memory.read(address, probe) != cpu::CopyResult::ok)
            throw std::runtime_error("native_web_member_unreadable");
        return address;
    }

    // Hidden iterator output in RDI, source vector in RSI. Preserve the
    // four padding bytes in CommonIterator and publish with one write.
    const auto out = r.rdi;
    field(out, 15);
    auto overlaps = [&](uint64_t at, uint64_t n) {
        return at && n && out <= field(at, n - 1) && out + 15 >= at;
    };
    if (overlaps(self, 24) || overlaps(v.body, 80) || overlaps(v.first, 24 * v.count))
        throw std::runtime_error("native_web_invalid_output");
    const uint64_t element = v.first + (op == Query::end ? v.count * 24 : 0);
    const auto padding = uint64_t(read_scalar<uint32_t>(memory, out, 4)) << 32;
    const std::array<uint64_t, 2> result{padding, element};
    if (memory.write(out, std::bit_cast<std::array<uint8_t, 16>>(result)) != cpu::CopyResult::ok)
        throw std::runtime_error("native_web_output_denied");
    return out;
}
}
