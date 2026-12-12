#include "ps5/content.hpp"

#include <chrono>
#include <unistd.h>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace ps5::content;

void write(const fs::path& path, const char* data) {
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(path, std::ios::app);
    out << data;
    out.close();
}

void expect_change(const fs::path& path, auto mutate) {
    ImageFile file(path);
    auto first = file.read([](const Bytes&) {});
    bool verified = false;
    try {
        file.read([&](const Bytes& second) {
            if (first != second) throw std::runtime_error("unexpected_bytes");
            // Both digests would agree. Change the source before verification
            // finishes, without relying on the speed of the read or a timer.
            mutate();
            verified = true;
        });
    } catch (const std::runtime_error& error) {
        if (verified && std::string_view(error.what()) == "source_changed") return;
        throw;
    }
    throw std::runtime_error("source_change_missed");
}

int main() try {
    auto pattern = (fs::temp_directory_path() / "snapshot-XXXXXX").string();
    if (!mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp");
    struct Temp {
        fs::path path;
        ~Temp() { std::error_code ec; fs::remove_all(path, ec); }
    } temp{pattern};
    auto image = temp.path / "image";
    write(image, "abc");
    expect_change(image, [&] { write(image, "d"); });
    expect_change(image, [&] {
        auto replacement = temp.path / "copy";
        fs::copy_file(image, replacement);
        fs::rename(replacement, image);
    });
    expect_change(image, [&] {
        fs::last_write_time(image, fs::last_write_time(image) - std::chrono::seconds(2));
    });
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
