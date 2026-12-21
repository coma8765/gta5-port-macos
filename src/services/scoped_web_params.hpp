#pragma once

#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs libSceNpCppWebApi NIDs grouped by shared ABI. AnyPS5 7251c7a8
// libSceNpCppWebApi/Export.cpp:48-89, 126-163. Guest pointers are opaque.
inline constexpr std::array<std::string_view, 53> web_transaction_nids{
    // Construct (16)
    "MVExpBYTEow", "mqXwMzp+7pE", "A3vS8-6YhBM", "F-KitvVOrpQ", "SK2UF3FYqM4",
    "+cHQSR34crs", "VKaRucCPRyU", "ANB19+6-3fg", "MMz3pWjeeqA", "rq73eO5xSRc",
    "k1DeKHg-DP4", "S-tuNnMKjfQ", "N1VZUoOe-sc", "OIvAnAUdbQ8", "ijijXYpJzC8",
    "K81QQXNxZuk",
    // Set callback (15)
    "UK3vHMLAEU4", "yORnm6N3rGA", "0j0VGxauPyk", "s7XXk0rxSgg", "en5OPAbvUvM",
    "H32OB1-nHY8", "hXpbG6ohjf0", "rOO80s82v6E", "U0UZgsGu4gQ", "02gbYCyrzhk",
    "EdeUwNA6caY", "yj73o2yhIcM", "oIAblY6YUTQ", "x4sp8UN8lkQ", "rGChFIFjACs",
    // Get response option (11)
    "hHrerDFHKj0", "HxgY49RI8SE", "mjChPky6hL0", "M5lMr-PhjMM", "pPWv2pOXj5w",
    "9Q8+OX+sjzY", "gtsc5Wj9bno", "Y-YDvEIUIf4", "JUY2UF+z+XE", "y7FUfrz4kGI",
    "0lz+-52BAGY",
    // Set response option (11)
    "PWBfEpSHJHo", "mfsiKgM1X2c", "s+IPZZwEOpE", "3fL9p8rBpUc", "FxPu4oxlSt4",
    "7XqwuTnyKLM", "-CUwqF53QR0", "NK+6hN++9rA", "mieJ+AVFBnQ", "j-Fwh0bKH6Y",
    "OYOeKdm6Jrg",
};
inline constexpr std::array<std::string_view, 41> web_parameter_nids{
    // Construct (23)
    "Bbc2pDcwP0g", "IQOtjPPUJZM", "dAGTHaOuY20", "WPvvEKLEX2c", "E8BmtbByVKs",
    "7dI1j4ItuHE", "faLX3UugvMA", "IXXc85fjOzA", "GIBhqoeiiho", "XkdGinZ2HtA",
    "exkGQSIrF+U", "P3daBLFFREw", "kz2Z38yTLq0", "bTZjr816ME4", "5TwSfklv4m8",
    "K+AkNLmYoRo", "ZBkm0cyqmsU", "TIdDZeVUTJ4", "oYUTamHByZI", "ocg6JEGRtz0",
    "fXY2I1W0WwI", "LotMMhPqWp0", "olf4MzGpXWM",
    // Terminate (18)
    "R5QhFOlpzjo", "7GiaU8HwHlE", "xxdwmfFNjjE", "MPQDL+np6mI", "ktGKgTDt-nU",
    "E+lI7Bs1zlw", "jWoi+KzyT8M", "H7OgYdLtOB4", "HI4KqGUlOUc", "Hn-T0hnkwg8",
    "UM5sJwwMUuI", "prJ++4gQB9U", "pWE9pFFi68Q", "s5xvFcUb3Ao", "7WIhb86+Kl4",
    "6jztgmozVEI", "O-fW3bUQ3Ao", "Wh2-BPMYsmE",
};

inline uint64_t scoped_web_params(std::string_view nid, cpu::GuestMemory& memory,
                                  const cpu::Registers& r) {
    static_assert(std::endian::native == std::endian::little);
    constexpr uint32_t not_started = 0x80553508, invalid_handler = 0x80553503,
                       duplicate = 0x80553507, not_initialized = 0x80553510;
    constexpr auto fault = "invalid_web_parameter_memory";
    auto address = [&](uint64_t base, uint64_t offset, size_t size) {
        if (!base || base > UINT64_MAX - offset - (size - 1)) throw std::runtime_error(fault);
        return base + offset;
    };
    auto load = [&](uint64_t base, uint64_t offset, auto& value) {
        auto bytes = std::span(reinterpret_cast<uint8_t*>(&value), sizeof(value));
        if (memory.read(address(base, offset, sizeof(value)), bytes) != cpu::CopyResult::ok)
            throw std::runtime_error(fault);
    };
    auto store = [&](uint64_t base, uint64_t offset, const auto& value) {
        auto bytes = std::span(reinterpret_cast<const uint8_t*>(&value), sizeof(value));
        if (memory.write(address(base, offset, sizeof(value)), bytes) != cpu::CopyResult::ok)
            throw std::runtime_error(fault);
    };
    using Pair = std::array<uint64_t, 2>;
    constexpr size_t callback = 16, get_option = callback + 15, set_option = get_option + 11;
    constexpr size_t terminate = 23;
    const auto entry = std::ranges::find(web_transaction_nids, nid);
    if (entry == web_transaction_nids.end()) {
        const auto param = std::ranges::find(web_parameter_nids, nid);
        if (param == web_parameter_nids.end()) throw std::runtime_error("unsupported_web_parameter");
        if (param >= web_parameter_nids.begin() + terminate) {
            uint64_t implementation{};
            load(r.rdi, 8, implementation);
            if (!implementation) return not_initialized;
            store(r.rdi, 8, uint64_t{});
            return 0;
        }
    }
    const auto tx = size_t(entry - web_transaction_nids.begin());
    if (tx < callback || entry == web_transaction_nids.end()) {
        store(r.rdi, 0, Pair{});
        return 0;
    }
    Pair self{};
    load(r.rdi, 0, self);
    const auto [context, body] = self;
    if (tx >= get_option && tx < set_option) {
        uint64_t option{};
        if (body) load(body, 0x78, option);
        return option;
    }
    if (!context || !body) return not_started;
    if (tx >= set_option) {
        store(body, 0x78, r.rsi);
        return 0;
    }
    if (!r.rsi || !r.rdx) return invalid_handler;
    Pair prior{};
    load(body, 0x98, prior);
    if (prior[0] && prior[1]) return duplicate;
    // One indivisible guest write. Never invoke or retain host callbacks.
    store(body, 0x98, std::array{r.rsi, r.rdx, r.rcx});
    return 0;
}
}
