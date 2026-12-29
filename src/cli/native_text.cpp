#include "runtime/native_callbacks.hpp"
#include "runtime/native_seeds.hpp"

#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <sstream>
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
    const char* callbacks = nullptr;
    const char* seeds = nullptr;
    bool valid = argc >= 3 && argc % 2 == 1;
    for (int i = 3; valid && i < argc; i += 2) {
        const std::string_view option = argv[i];
        if (option == "--callbacks" && !callbacks) callbacks = argv[i+1];
        else if (option == "--seeds" && !seeds) seeds = argv[i+1];
        else valid = false;
    }
    if (!valid) {
        std::cerr << "usage: ps5_native_text SOURCE NEW_FILE [--callbacks PATH] [--seeds PATH]\n";
        return 2;
    }
    try {
        std::optional<std::string_view> selected;
        if (const char* digest = std::getenv("PS5_SELECTED_EXECUTABLE_SHA256")) selected = digest;
        ps5::loader::NativeImports imports;
        const auto text = ps5::runtime::native_text(*ps5::content::open_tree(argv[1]), selected,
                                                    callbacks ? &imports : nullptr);
        const auto& range = text.single_range();
        write_new(argv[2], range.bytes);
        bool wrote_callbacks = false;
        try {
            auto write_rows = [](const char* path, const std::string& data) {
                write_new(path, {reinterpret_cast<const uint8_t*>(data.data()), data.size()});
            };
            if (callbacks) {
                std::ostringstream rows;
                for (const auto& [slot, reg] : ps5::runtime::callback_slots(text.image, imports))
                    rows << slot << ' ' << reg << '\n';
                write_rows(callbacks, rows.str());
                wrote_callbacks = true;
            }
            if (seeds) write_rows(seeds, ps5::runtime::native_seeds(text));
        } catch (...) {
            if (wrote_callbacks) unlink(callbacks);
            unlink(argv[2]);
            throw;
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
