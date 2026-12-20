#pragma once
#include <atomic>

namespace ps5::runtime::live_profile {
int run_scoped_live(const char* source, const std::atomic_bool& interrupted, const char* capture_path = nullptr);
}
