#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace ps5::content {
using Bytes = std::vector<uint8_t>;
// The startup experiment only looks up exact names in the application root.
using Source = std::function<std::optional<Bytes>(std::string_view)>;
Source open_source(const std::filesystem::path& path);
Source open_image(Bytes image);
}
