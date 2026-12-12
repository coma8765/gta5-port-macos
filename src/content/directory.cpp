#include "content/content.hpp"

#include <fstream>
#include <stdexcept>

namespace ps5::content {
namespace fs = std::filesystem;

static Bytes read_file(const fs::path& path, size_t limit) {
    if (!fs::is_regular_file(fs::symlink_status(path)))
        throw std::runtime_error("not_regular_file");
    auto size = fs::file_size(path);
    if (size > limit) throw std::runtime_error("file_too_large");
    Bytes bytes(size);
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size))
        throw std::runtime_error("read_failed");
    return bytes;
}

Source open_source(const fs::path& path) {
    if (!fs::is_directory(fs::symlink_status(path)))
        return open_image(read_file(path, 256 << 20));

    return [path](std::string_view name) -> std::optional<Bytes> {
        if (name.empty() || name == "." || name == ".." ||
            name.find_first_of("/\\") != name.npos || name.find('\0') != name.npos)
            throw std::runtime_error("invalid_name");
        // Avoid a case-folding filesystem silently selecting another file.
        for (const auto& entry : fs::directory_iterator(path)) {
            if (entry.path().filename() == name)
                return read_file(entry.path(), 64 << 20);
        }
        return std::nullopt;
    };
}
}
