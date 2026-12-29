#include "runtime/module_read.hpp"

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

void expect_error(std::string_view reason, auto action) {
    try {
        action();
    } catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::runtime_error("expected failure: " + std::string(reason));
}

void image_formats(const fs::path& root) {
    auto check = [](const fs::path& path, std::string_view reason) {
        expect_error(reason, [&] { open_tree(path); });
        expect_error(reason, [&] {
            ImageFile(path).read([](const Bytes&) { throw std::runtime_error("unexpected_digest"); });
        });
    };
    auto package = [&](const char* name, const char* magic, std::string_view reason) {
        auto path = root / name;
        write(path, magic);
        check(path, reason);
        fs::resize_file(path, snapshot_limit + 1);
        check(path, reason);
    };
    package("first", "\x7f" "FIH", "unsupported_fih_package");
    package("second", "\x7f" "LIH", "unsupported_lih_package");
    if (open_tree(root)->read("first", 0, 4) != Bytes{0x7f, 'F', 'I', 'H'})
        throw std::runtime_error("directory_data");

    auto other = root / "other.pkg";
    for (auto magic : {"\x7f" "FIX", "\x7f" "LIX", "\x7f" "XIH"}) {
        write(other, magic);
        fs::resize_file(other, snapshot_limit + 1);
        check(other, "file_too_large");
        fs::resize_file(other, 0);
    }
}

void modules(const fs::path& root) {
    using namespace ps5::runtime;
    constexpr size_t chunk = 64u << 20, size = chunk + 1;
    static_assert(module_read_budget == 256u << 20);
    auto path = root / "mod";
    write(path, "A");
    fs::resize_file(path, chunk);
    write(path, "B");
    auto tree = open_directory(root);
    uint64_t remaining = size;
    {
        auto bytes = read_planned_module(*tree, "mod", remaining);
        if (!bytes || bytes->size() != size || bytes->front() != 'A' || bytes->back() != 'B' || remaining)
            throw std::runtime_error("stable_module");
    }
    expect_error("module_read_limit", [&] { read_planned_module(*tree, "mod", remaining); });
    expect_error("module_read_limit", [&] { read_module(*tree, "mod", module_read_budget + 1); });
    expect_error("file_too_large", [&] { tree->read("mod", 0, size); });

    auto next = root / "next";
    write(next, "X");
    fs::resize_file(next, chunk);
    write(next, "Y");
    std::vector<size_t> offsets;
    expect_error("source_changed", [&] {
        read_snapshot(*tree, "mod", size, [&](size_t done) {
            offsets.push_back(done);
            if (done == chunk) fs::rename(next, path);
        });
    });
    if (offsets != std::vector<size_t>{chunk, size}) throw std::runtime_error("chunk_boundaries");

    struct Generated final : Tree {
        bool shorten{};
        std::vector<Entry> list(std::string_view) const override { return {}; }
        std::optional<Entry> stat(std::string_view) const override { return {}; }
        Bytes read(std::string_view, uint64_t offset, size_t count) const override {
            if (count > chunk) throw std::runtime_error("oversized_read");
            if (shorten && count == 1) return {};
            return Bytes(count, offset == chunk ? 'B' : 'A');
        }
    } generated;
    {
        auto bytes = read_module(generated, "mod", size);
        if (bytes.size() != size || bytes.front() != 'A' || bytes.back() != 'B')
            throw std::runtime_error("adapter_module");
    }
    generated.shorten = true;
    for (size_t length : {size_t{1}, size})
        expect_error("short_module_read", [&] { read_module(generated, "mod", length); });
}

int main() try {
    auto pattern = (fs::temp_directory_path() / "snapshot-XXXXXX").string();
    if (!mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp");
    struct Temp {
        fs::path path;
        ~Temp() { std::error_code ec; fs::remove_all(path, ec); }
    } temp{pattern};
    image_formats(temp.path);
    modules(temp.path);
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
