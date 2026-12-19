#pragma once
#include "runtime/bounded.hpp"

#include <filesystem>

namespace ps5::runtime::live_profile {
// The path is a new private run directory. A trusted renderer and the guest
// runner exchange the capture, registration and completed writes locally.
SubmissionDisposition progress_submission(const Result&, cpu::Engine&, std::stop_token,
                                           const std::filesystem::path& run_directory);
std::string registration_receipt(const Result&, std::span<const uint8_t>);
}
