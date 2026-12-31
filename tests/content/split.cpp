// Host-side integration only. Pass a private split root to compare actual
// archive ranges with independent reads. No guest execution or output bytes.
#include "ps5/content.hpp"
#include "content/internal.hpp"

#include <algorithm>
#include <chrono>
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

void directory_runs(const Tree& tree, const fs::path& app) {
    using detail::DirectoryRun;
    using detail::open_directory_run;
    constexpr auto archive = "levels_concat.rpf";
    const auto size = fs::file_size(app/archive);
    auto run = open_directory_run(tree, archive, size);
    check(run && run->read(high, 64) == Bytes(64, 'b') && run->read(0, 64) == Bytes(64, 'a'));
    check(run->read(size-64, 64) == Bytes(64, 'c') && run->read(size, 0).empty());
    expect_error("file_range", [&] { run->read(size-1, 2); });
    expect_error("file_range", [&] { run->read(UINT64_MAX, 1); });
    expect_error("file_too_large", [&] { run->read(0, (64 << 20)+1); });
    run->verify();
    expect_error("source_changed", [&] { open_directory_run(tree, archive, size-1); });
    expect_error("not_regular_file", [&] { open_directory_run(tree, "sce_module", 0); });
    expect_error("invalid_name", [&] { open_directory_run(tree, "sce_module/../eboot.bin", 64); });
    for (auto path : {"sce_module/LIBC.PRX", "SCE_MODULE/libc.prx", "hidden", "app0/levels_concat.rpf"})
        expect_error("missing_path", [&] { open_directory_run(tree, path, 64); });

    run = open_directory_run(tree, "sce_module/libc.prx", 64);
    check(run && run->read(0, 1) == Bytes{'l'});
    for (size_t i = 1; i < DirectoryRun::max_reads; ++i) check(run->read(0, 1) == Bytes{'l'});
    expect_error("directory_run_limit", [&] { run->read(0, 1); });
    run->verify();
    run = open_directory_run(tree, archive, size);
    check(run->read(0, DirectoryRun::max_bytes-1).size() == DirectoryRun::max_bytes-1);
    check(run->read(0, 1) == Bytes{'a'});
    expect_error("directory_run_limit", [&] { run->read(0, 1); });
    run->verify();

    // A pinned descriptor still points at the old bytes after replacement.
    const auto path = app/"part";
    std::ofstream(path) << "old";
    run = open_directory_run(tree, "part", 3);
    std::ofstream(app/"replacement") << "new";
    fs::rename(app/"replacement", path);
    check(run->read(0, 1) == Bytes{'o'});
    expect_error("source_changed", [&] { run->verify(); });
    run = open_directory_run(tree, "part", 3);
    check(run->read(0, 1) == Bytes{'n'});
    std::ofstream(path) << "abc";
    fs::last_write_time(path, fs::last_write_time(path) - std::chrono::seconds(2));
    expect_error("source_changed", [&] { run->verify(); });
    run = open_directory_run(tree, "part", 3);
    fs::resize_file(path, 1);
    expect_error("source_changed", [&] { run->verify(); });
    run = open_directory_run(tree, "part", 1);
    fs::remove(path);
    fs::create_symlink(app/archive, path);
    expect_error("not_regular_file", [&] { run->verify(); });
    expect_error("not_regular_file", [&] { open_directory_run(tree, "part", size); });
    fs::remove(path);

    struct OtherTree final : Tree {
        std::vector<Entry> list(std::string_view) const override { return {}; }
        std::optional<Entry> stat(std::string_view) const override { return {}; }
        Bytes read(std::string_view, uint64_t, size_t) const override { return {'x'}; }
    } other;
    check(!open_directory_run(other, "part", 1) && other.read("part", 0, 1) == Bytes{'x'});
}

void split_libraries(const Tree& tree, const fs::path& app, const fs::path& source) {
    for (std::string dir : {"Media/Modules", "Media/Plugins"}) {
        fs::create_directories(app/dir/"nested");
        fs::create_directories(source/dir/"nested");
        const auto path = dir + "/test.prx";
        std::ofstream(app/path) << "asset";
        std::ofstream(source/path) << "elf";
        std::ofstream(app/dir/"only.prx") << "a";
        std::ofstream(source/dir/"private.prx") << "p";
        for (auto name : {"data.bin", "other.sprx", "nested/child.prx", "case.prx"})
            std::ofstream(app/dir/name) << "a";
        for (auto name : {"data.bin", "other.sprx", "nested/child.prx", "Case.prx"})
            std::ofstream(source/dir/name) << "s";

        auto entries = tree.list(dir);
        auto entry = std::ranges::find(entries, "test.prx", &Entry::name);
        check(entries.size() == 6 && entry != entries.end() && entry->size == 3);
        auto item = tree.stat(path);
        check(item && !item->directory && item->size == 3 && tree.read(path, 1, 2) == Bytes{'l', 'f'});
        check(read_snapshot(tree, path, 3) == Bytes{'e', 'l', 'f'});
        check(!tree.stat(dir + "/private.prx") && !tree.stat(dir + "/Case.prx"));
        for (auto name : {"only.prx", "data.bin", "other.sprx", "nested/child.prx", "case.prx"})
            check(tree.read(dir + "/" + name, 0, 1) == Bytes{'a'});

        // A same-size change of selection must still invalidate a pinned read.
        std::ofstream(app/path) << "app";
        expect_error("source_changed", [&] {
            read_snapshot(tree, path, 3, [&](size_t) { fs::remove(source/path); });
        });
        check(read_snapshot(tree, path, 3) == Bytes{'a', 'p', 'p'});
        expect_error("source_changed", [&] {
            read_snapshot(tree, path, 3, [&](size_t) { std::ofstream(source/path) << "elf"; });
        });

        fs::remove(source/path);
        fs::create_symlink(app/path, source/path);
        expect_error("not_regular_file", [&] { tree.stat(path); });
        expect_error("not_regular_file", [&] { tree.list(dir); });
        fs::remove(source/path);
        fs::create_directory(source/path);
        expect_error("not_regular_file", [&] { tree.read(path, 0, 1); });
        fs::rename(source/dir, source/(dir + ".saved"));
        fs::create_directory_symlink(app/dir, source/dir);
        expect_error("not_regular_file", [&] { tree.stat(path); });
    }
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
    directory_runs(*tree, app);
    split_libraries(*tree, app, source);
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
