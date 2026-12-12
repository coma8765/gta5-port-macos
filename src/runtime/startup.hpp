#pragma once
#include "ps5/loader.hpp"

namespace ps5::runtime {
std::vector<std::string> startup_blockers(const loader::Plan&);
std::vector<std::string> private_blockers(const loader::Plan&);
}
