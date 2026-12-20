#pragma once
#include <csignal>

namespace ps5::runtime::live_profile {
int run_scoped_live(const char* source, const volatile std::sig_atomic_t& interrupted);
}
