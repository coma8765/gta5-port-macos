#include "window_shader_config.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>

using namespace ps5::runtime::live_profile;
namespace fs = std::filesystem;

namespace {
struct Scratch {
    fs::path path;
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "shader config XXXXXX").string();
        if (!::mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp");
        path = fs::canonical(pattern);
    }
    ~Scratch() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void fixture(const fs::path& path, bool executable) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << "fixture";
    if (executable) fs::permissions(path, fs::perms::owner_exec, fs::perm_options::add);
}
}

int main() {
    Scratch tmp;
    const auto root = tmp.path / "local exporter";
    const fs::path metal_bin = "mounted/Metal.xctoolchain/usr/metal/32023/bin";
    const auto bundled = root / "apple-toolchain" / metal_bin;
    const auto select = [&](const char* metal = nullptr) {
        return automatic_window_tools(true, true, false, false, root.c_str(), metal).value();
    };
    for (auto name : {"compiler-x86-build/first_draw", "metal-build/translate_stage",
                      "spirv-tools-build/tools/spirv-val", "spirv-tools-build/tools/spirv-as",
                      "spirv-tools-build/tools/spirv-dis"})
        fixture(root / name, true);
    for (auto name : {"metal", "metallib", "metal-nm", "air-validate"}) fixture(bundled / name, true);

    // A clean installation consists of binaries and the build's worker.
    const auto worker = tmp.path / "installed scripts/live_export_worker.py";
    fixture(worker, false);
    auto tools = window_shader_tools(root, nullptr, worker);
    check(tools.error.empty() && tools.root == root && tools.metal == bundled &&
          tools.worker == worker && tools.python == LIVE_PYTHON, "installed worker");
    check(window_shader_tools(root, nullptr, tmp.path / "missing").error == "missing_shader_tool_worker",
          "missing worker");
    check(window_shader_tools(root, nullptr, worker, tmp.path / "missing").error == "missing_shader_tool_python",
          "missing interpreter");
    check(window_shader_tools(root, nullptr, fs::relative(worker)).error == "invalid_shader_tool_worker",
          "relative worker");
    const auto installed = automatic_window_tools(true, true, false, false, nullptr, nullptr, {}, root);
    check(installed && installed->error.empty() && installed->root == root && installed->metal == bundled,
          "build default without environment overrides");
    check(select().error.empty() && select("").error.empty(), "bundled toolchain");
    const auto current = bundled.parent_path().parent_path() / "current";
    fs::rename(bundled.parent_path(), current);
    const auto current_tools = select();
    check(current_tools.error.empty() && current_tools.metal == current / "bin",
          "current toolchain without a versioned directory");
    fs::rename(current, bundled.parent_path());
    check(!automatic_window_tools(false, true, false, false, root.c_str(), nullptr), "explicit mode");
    check(!automatic_window_tools(true, false, false, false, root.c_str(), nullptr), "headless");
    check(!automatic_window_tools(true, true, true, false, root.c_str(), nullptr), "checkpoint");
    check(!automatic_window_tools(true, true, false, true, root.c_str(), nullptr), "explicit library");
    for (const auto& path : {fs::path{}, fs::relative(root)})
        check(automatic_window_tools(true, true, false, false, path.c_str(), nullptr, {}, root).value().error ==
              "invalid_shader_tool_root", "invalid override cannot silently select installed tools");
    check(select(fs::relative(bundled).c_str()).error == "invalid_shader_tool_metal_bin", "relative override");
    check(select(tmp.path.c_str()).error == "missing_shader_tool_metal", "incomplete override");

    fs::rename(root / "apple-toolchain", tmp.path / "Metal tools");
    const auto override_bin = tmp.path / "Metal tools" / metal_bin;
    check(select().error == "missing_shader_tool_metal_bin" && select(override_bin.c_str()).error.empty(),
          "external toolchain");
    check(window_shader_tools(root, override_bin.c_str()).metal == override_bin, "selected Metal bin");
    const auto game = tmp.path / "game";
    fixture(game / "shader", true);
    check(::setenv("METAL_BIN_DIR", override_bin.c_str(), 1) == 0, "set Metal override");
    check(fs::equivalent(explicit_window_exporter(fs::relative(root), game), root), "relative CLI path");
    try {
        explicit_window_exporter(root, root);
        return 1;
    } catch (const std::invalid_argument& e) {
        check(std::string(e.what()) == "untrusted_shader_tool_root", "CLI game directory");
    }
    check(::unsetenv("METAL_BIN_DIR") == 0, "clear Metal override");
    auto resolve = [&](const fs::path& selected) {
        return window_shader_tools(root, override_bin.c_str(), worker, LIVE_PYTHON, selected);
    };
    check(resolve(game).error.empty(), "separate installation");
    check(resolve(root).error == "untrusted_shader_tool_root", "selected directory as exporter");
    check(resolve(worker.parent_path()).error == "untrusted_shader_tool_worker", "worker inside game");
    check(resolve(override_bin).error == "untrusted_shader_tool_metal_bin", "Metal inside game");
    fs::create_directory_symlink(root, game / "tools");
    check(window_shader_tools(game / "tools", override_bin.c_str(), worker, LIVE_PYTHON, game).error ==
          "untrusted_shader_tool_root", "game cannot select tools via a symlink");
    const auto compiler = root / "compiler-x86-build/first_draw";
    fs::remove(compiler);
    check(resolve(game).error == "missing_shader_tool_first_draw", "missing compiler");
    fs::create_symlink(game / "shader", compiler);
    check(resolve(game).error == "untrusted_shader_tool_first_draw", "compiler link into game");
    check(automatic_window_tools(true, true, false, false, nullptr, override_bin.c_str(), game, root).value().error ==
          "untrusted_shader_tool_first_draw", "game cannot supply compiler");
    fs::remove(compiler);
    fixture(compiler, true);
    const auto tool = root / "spirv-tools-build/tools/spirv-as";
    fs::permissions(tool, fs::perms::owner_read);
    check(resolve(game).error == "missing_shader_tool_spirv-as", "non-executable tool");
    fs::permissions(tool, fs::perms::owner_all);
    fs::remove(override_bin / "air-validate");
    fs::create_directory(override_bin / "air-validate");
    check(resolve(game).error == "missing_shader_tool_air-validate", "directory in place of tool");

    const auto first = create_window_shader_requests(tmp.path);
    std::ofstream(first / "retained") << "first";
    const auto second = create_window_shader_requests(tmp.path);
    check(first != second && fs::exists(first / "retained") && fs::is_empty(second), "session isolation");
    for (const auto& dir : {first, second}) {
        check(dir.parent_path() == tmp.path && fs::is_directory(dir), "request directory");
        check(fs::status(dir).permissions() == fs::perms::owner_all, "private permissions");
    }
    try {
        create_window_shader_requests(fs::relative(tmp.path));
        return 1;
    } catch (const std::runtime_error&) {}
}
