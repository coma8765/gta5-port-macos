#pragma once
#include "ps5/loader.hpp"

namespace ps5::loader {
void link(Plan&, const LinkOptions&);
std::vector<Provider> guest_exports(const Mapping&);
}
