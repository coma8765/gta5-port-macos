#pragma once
#include "ps5/content.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ps5::runtime {
// Only the original tools/fixtures test ABI is supported.
enum class Fixture { A, B };
struct Observation {
    std::string service;
    uint64_t resume_pc, stack_pointer, fs;
    uint32_t eax;
    std::optional<int32_t> caller_result;
    unsigned service_tick, ticks;
    bool operator==(const Observation&) const = default;
};

using Bytes = std::vector<uint8_t>;
enum class ReadCase { complete, cancel, unregistered };
void run_read(const content::Tree&, ReadCase);
Observation run_raw(Fixture, const Bytes& text, const Bytes& service_text);
Observation run_loaded(Fixture, const content::Tree& app, const Bytes& library);
}
