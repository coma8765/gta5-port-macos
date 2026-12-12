#pragma once

#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <stop_token>

namespace ps5::runtime {
struct Limits {
    unsigned max_dispatches{10000};
    std::chrono::milliseconds timeout{5000};
    std::stop_token cancel{};
};

struct Result {
    bool executed{};
    std::string stage{"preflight"}, module, target, reason;
    unsigned dispatches{};
    cpu::Exit exit{cpu::Reason::stopped, {}, {}};
    uint64_t elapsed_us{};
    std::optional<uint64_t> caller_word;
};

// Trusted generated programs only. The synthetic ABI assumes a single plain
// ELF with no initializers or TLS. Never route external CLI inputs here.
Result run_generated(std::string entry, const loader::Reader&, const loader::LinkOptions&,
                     Limits = {});
}
