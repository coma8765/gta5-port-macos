// Generated directories only. Exercise both loader and streaming paths.
#include "content/internal.hpp"
#include <algorithm>
#include <fstream>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace ps5::content;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("patch overlay mismatch at line " + std::to_string(line));
}

void expect(std::string_view reason, auto action) {
    try {
        action();
    } catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::runtime_error("expected " + std::string(reason));
}

void write(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    check(bool(std::ofstream(path) << text));
}

void paired(const fs::path& root) {
    auto app = root/"PPSA12345-app0", patch = root/"PPSA12345-app0-patch0-union";
    write(root/"eboot.bin", "loose");
    write(root/"report/log", "outside");
    write(app/"sce_sys/param.json", R"({"titleId":"PPSA12345","contentVersion":"01"})");
    // Equal sizes make a stale executable or libc indistinguishable by stat.
    write(app/"eboot.bin", "before");
    write(app/"sce_module/libc.prx", "lib-old");
    write(app/"assets/nested/a", "a");
    write(app/"assets/nested/b", "b");
    write(app/"assets/hidden/child", "child");
    write(app/"assets/replaced", "file");
    write(patch/"eboot.bin", "update");
    write(patch/"sce_sys/about/license", "extra");
    write(patch/"sce_module/libc.prx", "updated");
    write(patch/"assets/nested/b", "B");
    write(patch/"assets/nested/c", "C");
    write(patch/"assets/hidden", "h");
    write(patch/"assets/replaced/child", "c");

    // Selecting the patch alone must not inherit metadata from a sibling.
    expect("missing_metadata", [&] { describe(*open_tree(patch)); });
    const auto base = open_source(app), update = open_source(patch), merged = open_source(root);
    check(!update("sce_sys/param.json") && merged("sce_sys/param.json") == base("sce_sys/param.json"));
    check(merged("eboot.bin") == Bytes({'u','p','d','a','t','e'}));
    for (auto path : {"eboot.bin", "sce_module/libc.prx"}) {
        const auto original = base(path), replacement = update(path);
        check(original && replacement && original->size() == replacement->size());
        check(original != replacement && merged(path) == replacement);
    }
    for (auto tree : {open_directory(root), open_tree(root)}) {
        auto info = describe(*tree);
        check(info.title_id == "PPSA12345" && info.version == "01");
        check(tree->stat("eboot.bin")->size == 6 && tree->read("eboot.bin", 2, 2) == Bytes({'d','a'}));
        check(tree->list("").size() == 4 && tree->list("sce_sys").size() == 2);
        check(!tree->stat("PPSA12345-app0") && !tree->stat("report") && !tree->stat("EBOOT.BIN"));
        check(!tree->stat("PPSA12345-app0-patch0-union"));
        auto names = tree->list("assets/nested");
        check(names.size() == 3 && names[0].name == "a" && names[1].name == "b" && names[2].name == "c");
        check(tree->read("assets/nested/a", 0, 1) == Bytes{'a'});
        check(tree->read("assets/nested/b", 0, 1) == Bytes{'B'});
        check(tree->read("assets/nested/c", 0, 1) == Bytes{'C'});
        check(tree->read("assets/hidden", 0, 1) == Bytes{'h'} && !tree->stat("assets/hidden/child"));
        check(tree->read("assets/replaced/child", 0, 1) == Bytes{'c'});
        expect("invalid_name", [&] { tree->stat("assets/../report"); });
        expect("file_range", [&] { tree->read("assets/nested/b", 0, 2); });
    }
    auto tree = open_tree(root);
    auto run = detail::open_directory_run(*tree, "sce_module/libc.prx", 7);
    check(run && run->read(0, 1) == Bytes{'u'});
    run->verify();

    // Recheck the winning file even if the two layers have identical sizes.
    auto current = patch/"assets/nested/a";
    expect("source_changed", [&] {
        read_snapshot(*tree, "assets/nested/a", 1, [&](size_t) { write(current, "A"); });
    });
    run = detail::open_directory_run(*tree, "assets/nested/a", 1);
    fs::remove(current);
    expect("source_changed", [&] { run->verify(); });

    fs::create_symlink(root/"eboot.bin", current);
    expect("not_regular_file", [&] { tree->read("assets/nested/a", 0, 1); });
    fs::remove(current);
    write(patch/"assets/nested/A", "shadow");
    expect("duplicate_name", [&] { tree->stat("assets/nested/a"); });
    expect("duplicate_name", [&] { tree->list("assets/nested"); });

    write(patch/"sce_sys/param.json", R"({"titleId":"PPSA12345","contentVersion":"02"})");
    check(describe(*open_tree(root)).version == "02");
    write(patch/"sce_sys/param.json", R"({"titleId":"PPSA12346"})");
    expect("patch_title_mismatch", [&] { open_tree(root); });
    fs::create_directories(root/"PPSA12346-app0");
    fs::create_directories(root/"PPSA12346-app0-patch0-union");
    expect("ambiguous_patch_source", [&] { open_directory(root); });
}

void unprefixed(const fs::path& root) {
    write(root/"app0/eboot.bin", "base");
    write(root/"app0/sce_sys/param.json", "{}");
    write(root/"patch0-union/eboot.bin", "patch");
    check(open_tree(root)->read("eboot.bin", 0, 1) == Bytes{'p'});
    fs::rename(root/"patch0-union", root/"app0-patch0-union");
    check(open_tree(root)->read("eboot.bin", 0, 1) == Bytes{'p'});
    fs::rename(root/"app0-patch0-union", root/"PPSA11111-app0-patch0-union");
    check(!open_tree(root)->stat("eboot.bin")); // Unmatched update.
    fs::create_directory_symlink(root/"app0", root/"patch0-union");
    expect("not_regular_file", [&] { open_tree(root); });
    fs::remove(root/"patch0-union");
    write(root/"patch0-union", "invalid");
    expect("invalid_patch_source", [&] { open_tree(root); });
}
}

int main() {
    auto pattern = (fs::temp_directory_path() / "overlay-XXXXXX").string();
    check(mkdtemp(pattern.data()));
    struct Temp {
        fs::path path;
        ~Temp() { std::error_code ec; fs::remove_all(path, ec); }
    } temp{pattern};
    paired(temp.path/"paired");
    unprefixed(temp.path/"bare");
}
