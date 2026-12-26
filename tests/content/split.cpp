// Host-side integration only. Pass a private split root to compare actual
// archive ranges with independent reads. No guest execution or output bytes.
#include "ps5/content.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace ps5::content;

namespace {
constexpr uint64_t high = (1ull << 32) + 17;

void check(bool ok) {
    if (!ok) throw std::runtime_error("split content mismatch");
}

void expect_error(std::string_view reason, auto action) {
    try {
        action();
    } catch (const std::runtime_error& error) {
        if (error.what() == reason) return;
        throw;
    }
    throw std::runtime_error("accepted invalid split content");
}

void compare(const Tree& tree, const fs::path& dir, const std::string& path, uint64_t offset) {
    auto item = tree.stat(path);
    check(item && !item->directory && item->size == fs::file_size(dir/path));
    std::ifstream input(dir/path, std::ios::binary);
    Bytes bytes(64);
    check(bool(input.seekg(offset).read(reinterpret_cast<char*>(bytes.data()), bytes.size())));
    check(tree.read(path, offset, bytes.size()) == bytes);
}

void verify(const fs::path& root) {
    auto tree = open_tree(root);
    check(describe(*tree).entry == "eboot.bin");
    auto entries = tree->list("");
    check(std::ranges::is_sorted(entries, {}, &Entry::name));
    for (auto name : {"source", "app0", "file-list.txt", "EBOOT.BIN", "source/eboot.bin"})
        check(!tree->stat(name));
    for (auto name : {"eboot.bin", "sce_module", "sce_sys", "levels_concat.rpf"})
        check(std::ranges::count(entries, name, &Entry::name) == 1);
    compare(*tree, root/"source", "eboot.bin", 0);
    compare(*tree, root/"source", "sce_module/libc.prx", 0);
    compare(*tree, root/"app0", "levels_concat.rpf", 0);
    compare(*tree, root/"app0", "levels_concat.rpf", high);
    auto size = fs::file_size(root/"app0/levels_concat.rpf");
    compare(*tree, root/"app0", "levels_concat.rpf", size - 64);
    expect_error("file_range", [&] { tree->read("levels_concat.rpf", size - 1, 2); });
    expect_error("file_too_large", [&] { tree->read("levels_concat.rpf", 0, (64 << 20) + 1); });
    expect_error("invalid_name", [&] { tree->stat("sce_module/../eboot.bin"); });
}

void generated() {
    auto pattern = (fs::temp_directory_path() / "split-XXXXXX").string();
    check(mkdtemp(pattern.data()));
    struct Temp {
        fs::path path;
        ~Temp() { std::error_code ec; fs::remove_all(path, ec); }
    } temp{pattern};
    auto root = temp.path, app = root/"app0", source = root/"source";
    fs::create_directories(app/"sce_sys");
    fs::create_directories(source/"sce_module");
    std::ofstream(root/"file-list.txt") << "private";
    std::ofstream(source/"hidden") << "private";
    std::ofstream(source/"eboot.bin") << std::string(64, 'e');
    std::ofstream(source/"sce_module/libc.prx") << std::string(64, 'l');
    std::ofstream(app/"sce_sys/param.json") << "{}";
    {
        std::ofstream out(app/"levels_concat.rpf", std::ios::binary);
        out << std::string(64, 'a');
        out.seekp(high) << std::string(64, 'b') << std::string(64, 'c');
        check(bool(out));
    }
    verify(root);
    auto tree = open_tree(root);
    using Params = std::array<uint32_t, 4>;
    check(describe(*tree).user_defined_params == Params{});
    auto params = [&](std::string_view json) {
        std::ofstream(app/"sce_sys/param.json") << json;
        return describe(*tree).user_defined_params;
    };
    check(params(R"({"userDefinedParam1":-2147483648,"userDefinedParam2":4294967295,
                     "userDefinedParam3":-2,"userDefinedParam4":17})") ==
          Params{0x80000000, UINT32_MAX, 0xfffffffe, 17});
    check(params(R"({"nested":{"userDefinedParam1":42},"userDefinedParam3":7})") ==
          Params{0, 0, 7, 0});
    for (auto value : {"-2147483649", "4294967296", "1.0", "1e2", "true", "null", "\"3\"", "[]", "{}"})
        expect_error("invalid_metadata", [&] {
            params(std::string(R"({"userDefinedParam2":)") + value + "}");
        });
    check(params("{}") == Params{});
    check(!tree->stat("hidden") && tree->list("sce_module").size() == 1);
    fs::create_symlink(root/"file-list.txt", source/"sce_module/escape");
    expect_error("not_regular_file", [&] { tree->read("sce_module/escape", 0, 1); });
    std::ofstream(app/"EBOOT.BIN") << "ambiguous";
    expect_error("duplicate_name", [&] { open_tree(root); });
    fs::rename(source, root/"other");
    fs::create_directory_symlink(root/"other", source);
    expect_error("not_regular_file", [&] { open_tree(root); });
    std::ofstream(root/"eboot.bin") << "flat";
    check(open_tree(root)->read("eboot.bin", 0, 1) == Bytes{'f'});
}
}

int main(int argc, char** argv) try {
    if (argc == 1) generated();
    else if (argc == 2) verify(argv[1]);
    else return 2;
    std::cout << "split content ranges verified (host only)\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
