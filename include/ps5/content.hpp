#pragma once
#include "content/content.hpp"
#include <array>
#include <memory>
#include <span>
#include <string>

namespace ps5::content {
struct Entry {
    std::string name;
    uint64_t size{};
    bool directory{};
};
struct Application {
    std::string entry, title_id, version, title;
    std::vector<std::string> test_nids;
    std::array<uint32_t, 4> user_defined_params{};
    bool operator==(const Application&) const = default;
};
// Exact relative paths. Empty path denotes root. Only absence returns nullopt.
struct Tree {
    virtual ~Tree() = default;
    virtual std::vector<Entry> list(std::string_view path) const = 0;
    virtual std::optional<Entry> stat(std::string_view path) const = 0;
    virtual Bytes read(std::string_view path, uint64_t offset, size_t length) const = 0;
};
// Stage a whole file in bounded reads. Directory identity is checked after
// the final progress notification and before returning any bytes.
inline constexpr uint64_t snapshot_limit = 256u << 20;
Bytes read_snapshot(const Tree&, std::string_view path, uint64_t size,
                    const std::function<void(size_t)>& progress = {});

struct PackageVersions {
    std::string content, sdk, required_system;
};
// Open the parent of an app0 and patch0-union pair for a read-only overlay.
// Otherwise ordinary app directories take precedence over split installs,
// which expose source/{eboot.bin,sce_module} alongside app0/*. Direct .prx
// files in app0/Media/{Modules,Plugins} use exact counterparts in source
// when present. Other assets and the visible names still come from app0.
// Optional diagnostics on unsupported FIH/LIH input only. No launch authority.
std::shared_ptr<const Tree> open_tree(const std::filesystem::path&,
                                     std::optional<PackageVersions>* versions = nullptr);
// Require a directory even if the named source changes before open.
std::shared_ptr<const Tree> open_directory(const std::filesystem::path&);

// Pin a regular image across multiple reads. Metadata and path identity must
// remain stable through the supplied digest operation.
class ImageFile {
    struct State;
    std::shared_ptr<const State> state;
public:
    explicit ImageFile(const std::filesystem::path&);
    Bytes read(const std::function<void(const Bytes&)>& digest) const;
};

std::shared_ptr<const Tree> image_tree(Bytes);
Application describe(const Tree&);
// A zero expected count means the package supplied no independent count.
void validate_playgo_scenario(std::span<const uint8_t> bytes, uint16_t expected_count);
}
