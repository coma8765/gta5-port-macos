#include "runtime/native_seeds.hpp"

#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <unistd.h>

namespace {
void write_new(const char* path, std::span<const uint8_t> bytes) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) throw std::runtime_error("output_create_failed");
    while (!bytes.empty()) {
        const auto n = write(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        bytes = bytes.subspan(n);
    }
    if (close(fd) || !bytes.empty()) {
        unlink(path);
        throw std::runtime_error("output_write_failed");
    }
}
}

int main(int argc, char** argv) {
    if (argc != 3 && !(argc == 5 && std::string_view(argv[3]) == "--seeds")) {
        std::cerr << "usage: ps5_native_text SOURCE NEW_FILE [--seeds PATH]\n";
        return 2;
    }
    try {
        std::optional<std::string_view> selected;
        if (const char* digest = std::getenv("PS5_SELECTED_EXECUTABLE_SHA256")) selected = digest;
        const auto text = ps5::runtime::native_text(*ps5::content::open_tree(argv[1]), selected);
        const auto& range = text.single_range();
        write_new(argv[2], range.bytes);
        if (argc == 5) {
            try {
                const auto seeds = ps5::runtime::native_seeds(text);
                write_new(argv[4], {reinterpret_cast<const uint8_t*>(seeds.data()), seeds.size()});
            } catch (...) {
                unlink(argv[2]);
                throw;
            }
        }
        std::cout << range.base << ' ' << text.entry << '\n';
        return 0;
    } catch (const std::runtime_error& error) {
        std::cerr << "native_text: " << error.what() << '\n';
    } catch (const std::exception&) {
        std::cerr << "native_text: extraction_failed\n";
    }
    return 1;
}
