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
        return automatic_window_exporter(true, true, false, false, root.c_str(), metal);
    };
    for (auto name : {"inspect_continuation_export.py", "prepare_live_shader_handoff.py",
                      "regenerate_frame_pack.sh", "runs/genuine-restored/frame.ps5s",
                      "runs/genuine-restored/export/frame.json"})
        fixture(root / name, false);
    for (auto name : {"compiler-x86-build/first_draw", "metal-build/translate_stage",
                      "spirv-tools-build/tools/spirv-val", "spirv-tools-build/tools/spirv-as",
                      "spirv-tools-build/tools/spirv-dis"})
        fixture(root / name, true);
    for (auto name : {"metal", "metallib", "metal-nm", "air-validate"}) fixture(bundled / name, true);
    check(select() == root && select("") == root, "bundled toolchain");
    const auto current = bundled.parent_path().parent_path() / "current";
    fs::rename(bundled.parent_path(), current);
    check(select() == root, "current toolchain without a versioned directory");
    fs::rename(current, bundled.parent_path());
    check(automatic_window_exporter(false, true, false, false, root.c_str(), nullptr).empty(), "explicit mode");
    check(automatic_window_exporter(true, false, false, false, root.c_str(), nullptr).empty(), "headless");
    check(automatic_window_exporter(true, true, true, false, root.c_str(), nullptr).empty(), "checkpoint");
    check(automatic_window_exporter(true, true, false, true, root.c_str(), nullptr).empty(), "explicit library");
    check(automatic_window_exporter(true, true, false, false, nullptr, nullptr).empty(), "unset exporter");
    check(automatic_window_exporter(true, true, false, false, "", nullptr).empty(), "empty exporter");
    check(automatic_window_exporter(true, true, false, false, fs::relative(root).c_str(), nullptr).empty(),
          "relative exporter");
    check(select(fs::relative(bundled).c_str()).empty(), "relative override");
    check(select(tmp.path.c_str()).empty(), "incomplete override");

    fs::rename(root / "apple-toolchain", tmp.path / "Metal tools");
    const auto override_bin = tmp.path / "Metal tools" / metal_bin;
    check(select().empty() && select(override_bin.c_str()) == root, "external toolchain");
    const auto tool = root / "spirv-tools-build/tools/spirv-as";
    fs::permissions(tool, fs::perms::owner_read);
    check(select(override_bin.c_str()).empty(), "non-executable tool");
    fs::permissions(tool, fs::perms::owner_all);
    const auto handoff = root / "prepare_live_shader_handoff.py";
    fs::remove(handoff);
    check(select(override_bin.c_str()).empty(), "missing handoff");
    fixture(handoff, false);
    const auto frame = root / "runs/genuine-restored/frame.ps5s";
    fs::remove(frame);
    fs::create_directory(frame);
    check(select(override_bin.c_str()).empty(), "directory in place of frame");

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
