#include "observed_fixture.hpp"
#include "../../experiments/live/shader_projection.hpp"

#include <algorithm>
#include <array>
#include <iostream>

using namespace ps5::gpu;
using ps5::runtime::live_profile::project_shaders;

int main() try {
    auto input = observed_fixture();
    // Include the two user-data counts required by the live shader key.
    auto& words = input.commands.words;
    std::vector<size_t> draws;
    for (size_t i = 0; i < words.size(); i += ((words[i] >> 16) & 0x3fff) + 2) {
        if (words[i] == 0xc0012d00) draws.push_back(i);
        if ((words[i] & 0xffffff00) != 0xc0036300) continue;
        auto table = std::ranges::find(input.resources, words[i + 1], &Resource::address);
        if (table == input.resources.end()) return 1;
        constexpr std::array<Word, 4> counts{0x8b, 24, 0xb, 24};
        auto size = table->bytes.size();
        table->bytes.resize(size + sizeof(counts));
        std::memcpy(table->bytes.data() + size, counts.data(), sizeof(counts));
        words[i + 4] += 2;
    }
    if (draws.size() != 3) return 2;
    const auto original = input;
    for (size_t mask = 1; mask < 8; ++mask) {
        auto expected = original;
        std::vector<size_t> selected;
        for (size_t i = 0; i < 3; ++i) {
            if (mask & (1u << i)) selected.push_back(i);
            else {
                constexpr std::array<Word, 3> unchanged{0xc0017600, 0xb, 24};
                std::ranges::copy(unchanged, expected.commands.words.begin() + draws[i]);
            }
        }
        if (project_shaders(input, selected) != expected || input != original) return 3;
    }
    for (const std::vector<size_t>& bad : std::vector<std::vector<size_t>>{{}, {1, 1}, {2, 0}, {3}}) {
        try {
            project_shaders(input, bad);
            return 4;
        } catch (const std::invalid_argument&) {}
    }
    return input != original;
} catch (const Error& error) {
    std::cerr << error.reason << '\n';
    return 5;
}
