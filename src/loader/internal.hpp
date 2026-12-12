#pragma once
#include "ps5/loader.hpp"

namespace ps5::loader {
using LegacyServices = std::map<std::string, uint64_t>;
bool valid_runtime_address(const Plan&, const Provider&);
std::string qualify_native(const Plan&, const std::vector<NativeDependency>&, LinkOptions&);
void link(Plan&, const LinkOptions&, const LegacyServices&);
std::vector<Provider> guest_exports(const Mapping&);
}
