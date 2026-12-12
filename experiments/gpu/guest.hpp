#pragma once
#include "runtime/session.hpp"
#include "gpu/commands.hpp"

#include <filesystem>

namespace ps5::runtime {
int run_draw(const std::filesystem::path& directory, char variant,
             const Submit&, const Flip&);
}
