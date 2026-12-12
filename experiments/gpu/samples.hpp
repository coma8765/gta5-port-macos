#pragma once
#include "macos/presenter.hpp"
#include <filesystem>

// The caller owns the pixels after a successful flip. Only pass a synchronous
// presenter if it waits for actual display before returning success.
int synthetic_frame(bool half, DisplayFrame& frame);
int generated_frame(const std::filesystem::path& directory, char variant,
                    DisplayFrame& frame, const Present& present = {});
