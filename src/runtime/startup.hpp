#pragma once
#include "ps5/loader.hpp"

namespace ps5::runtime {
// Only the scoped launcher supplies an installed __tls_get_addr trap.
std::vector<std::string> startup_blockers(const loader::Plan&, uint64_t tls_resolver = 0);
std::vector<std::string> private_blockers(const loader::Plan&);
}
