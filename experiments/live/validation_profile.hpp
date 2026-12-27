#pragma once
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::runtime::live_profile {
// Explicit diagnostics only. No profile lookup in a normal launch.
std::string read_validation_profile(const char* filename);

struct ProfileReader {
    static constexpr size_t max_bytes = 8192;
    std::string_view text;

    static void check(bool valid) {
        if (!valid) throw std::runtime_error("invalid_validation_profile");
    }
    explicit ProfileReader(std::string_view data) : text(data) { check(text.size() <= max_bytes); }
    std::string_view field(char delimiter = ' ') {
        const auto n = text.find(delimiter);
        check(n != text.npos && n && text.find_first_of(" \n\t\r") == n);
        const auto value = text.substr(0, n);
        text.remove_prefix(n + 1);
        return value;
    }
    template<typename T = uint32_t>
    T number(char delimiter = ' ') {
        const auto word = field(delimiter);
        const auto end = word.data() + word.size();
        T value{};
        auto result = std::from_chars(word.data(), end, value);
        check(result.ec == std::errc{} && result.ptr == end);
        return value;
    }
    std::string digest(char delimiter) {
        const auto word = field(delimiter);
        check(word.size() == 64 && word.find_first_not_of("0123456789abcdef") == word.npos);
        return std::string(word);
    }
};

struct SamplingProfile {
    struct Range { uint32_t first, last; };
    using Ranges = std::vector<Range>;
    Ranges samples, detail, pixels;
    uint32_t ordinal, offset, size, rgba_bytes;

    static bool includes(const Ranges& ranges, uint32_t seq) {
        return std::any_of(ranges.begin(), ranges.end(), [=](auto r) { return seq >= r.first && seq <= r.last; });
    }
    static SamplingProfile parse(std::string_view text) {
        ProfileReader in(text);
        in.check(in.field('\n') == "sampling-v1");
        SamplingProfile p{};
        p.ordinal = in.number();
        p.offset = in.number();
        p.size = in.number();
        p.rgba_bytes = in.number('\n');
        in.check(p.size && p.size <= 1024 * 1024 && p.rgba_bytes && p.rgba_bytes % 4 == 0 &&
                 p.rgba_bytes <= (256u << 20));
        unsigned remaining = 256;
        while (!in.text.empty()) {
            auto kind = in.field();
            in.check(kind == "sample" || kind == "detail" || kind == "pixels");
            auto& ranges = kind == "sample" ? p.samples : kind == "detail" ? p.detail : p.pixels;
            Range r{in.number(), in.number('\n')};
            in.check(r.first && r.first <= r.last && r.last - r.first < remaining &&
                     (ranges.empty() || r.first > ranges.back().last));
            remaining -= r.last - r.first + 1;
            ranges.push_back(r);
        }
        in.check(!p.samples.empty() && !p.detail.empty() && !p.pixels.empty());
        return p;
    }
};
}
