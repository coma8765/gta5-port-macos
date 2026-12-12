#pragma once
#include "runtime/session.hpp"
#include "gpu/commands.hpp"

#include <filesystem>

namespace ps5::runtime {
// One verified, freshly mapped fixture per session.
struct DrawGuest {
    uint64_t base;
    std::unique_ptr<cpu::Engine> engine;
    Session session;

    DrawGuest(const std::filesystem::path& directory, char variant);
    int run(const Submit&, const Flip&);
};
}
