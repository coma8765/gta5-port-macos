#pragma once
#include "ps5/loader.hpp"

namespace ps5::loader {
using LegacyServices = std::map<std::string, uint64_t>;
void link(Plan&, const LinkOptions&, const LegacyServices&);
std::vector<Provider> guest_exports(const Mapping&);
}
