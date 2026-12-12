#include "ps5/content.hpp"

#include <fstream>
#include <stdexcept>
#include <unistd.h>

using namespace ps5::content;
namespace fs = std::filesystem;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("content expectation failed");
}

template<class F> static void expect_error(F action, std::string_view reason) {
    try {
        action();
    } catch (const std::runtime_error& e) {
        if (reason == e.what()) return;
        throw;
    }
    throw std::runtime_error("accepted invalid content");
}

static constexpr std::string_view names[] = {
    "eboot.bin", "123456789012345", "1234567890123456", "libSceAgcDriver.prx"
};

int main() {
    auto root = fs::current_path() / ("content-" + std::to_string(getpid()));
    check(fs::create_directory(root));
    for (auto name : names) std::ofstream(root/name) << name;
    fs::create_symlink("eboot.bin", root/"other");
    auto dir = open_source(root);
    check(!dir("EBOOT.BIN"));
    expect_error([&] { dir("../eboot.bin"); }, "invalid_name");
    expect_error([&] { dir("other"); }, "not_regular_file");
    for (auto name : names) check(dir(name) == Bytes(name.begin(), name.end()));
    fs::create_directory(root/"sce_sys");
    fs::create_symlink("sce_sys", root/"another");
    fs::create_directory_symlink(root.parent_path(), root/"sce_sys"/"escape");
    auto tree = open_tree(root);
    for (auto path : {"/eboot.bin", "../escape", "sce_sys//file", "a/./b", "a/", "a\\b"})
        expect_error([&] { tree->stat(path); }, "invalid_name");
    expect_error([&] { tree->stat(std::string("a\0b", 3)); }, "invalid_name");
    expect_error([&] { tree->stat("another/entry"); }, "not_regular_file");
    expect_error([&] { tree->stat("sce_sys/escape/file"); }, "not_regular_file");
    expect_error([&] { tree->read("eboot.bin", UINT64_MAX, 1); }, "file_range");
    expect_error([&] { describe(*tree); }, "missing_metadata");

    auto metadata = [&](std::string_view json) {
        std::ofstream(root/"sce_sys"/"param.json") << json;
        return describe(*tree);
    };
    check(metadata("{}").entry == "eboot.bin");
    std::ofstream(root/"sce_sys"/"guest") << "ok";
    check(metadata(R"({"entry":"sce_sys\/guest"})").entry == "sce_sys/guest");
    for (auto text : {R"({"entry":"eboot.bin","\u0065ntry":"other"})",
                      R"({"entry":42})", R"({"test_nids":[0]})", R"({"entry":""})",
                      R"({"titleId":"\ud800"})", R"({"entry":"ab\u0000cd"})", "[]", "{", "{}x"})
        expect_error([&] { metadata(text); }, "invalid_metadata");
    expect_error([&] { metadata(R"({"entry":"../guest"})"); }, "invalid_name");
    expect_error([&] { metadata(R"({"entry":"sce_sys"})"); }, "invalid_entry");
    expect_error([&] { metadata(R"({"entry":"absent"})"); }, "missing_entry");
    fs::remove_all(root);
}
