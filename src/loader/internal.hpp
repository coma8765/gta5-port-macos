#pragma once
#include "ps5/loader.hpp"

namespace ps5::loader {
void link(Plan&, const LinkOptions&);
void link(Plan&, const std::map<std::string, uint64_t>& services);
}
