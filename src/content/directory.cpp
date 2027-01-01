#include "internal.hpp"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace ps5::content {
namespace {
struct Handle {
    int fd;
    explicit Handle(int value) : fd(value) {
        if (fd < 0) throw std::runtime_error("source_io");
    }
    Handle(const Handle&) = delete;
    ~Handle() { close(fd); }
    void descend(int child) {
        if (child < 0) throw std::runtime_error("source_io");
        close(fd);
        fd = child;
    }
};

Entry attributes(int fd, std::string name) {
    struct stat st;
    if (fstat(fd, &st)) throw std::runtime_error("source_io");
    if (S_ISDIR(st.st_mode)) return {name, 0, true};
    if (!S_ISREG(st.st_mode)) throw std::runtime_error("not_regular_file");
    return {name, uint64_t(st.st_size), false};
}

Bytes read_file(int fd, uint64_t at, size_t length) {
    Bytes bytes(length);
    for (size_t done = 0; done < length;) {
        auto n = pread(fd, bytes.data() + done, length - done, at + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("read_failed");
        done += n;
    }
    return bytes;
}

// Open a new directory description for each scan to avoid sharing cursor state.
std::vector<std::string> names(int fd) {
    int scan = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan < 0) throw std::runtime_error("not_directory");
    std::unique_ptr<DIR, decltype(&closedir)> dir(fdopendir(scan), closedir);
    if (!dir) {
        close(scan);
        throw std::runtime_error("source_io");
    }
    std::vector<std::string> result;
    std::set<std::string> folded;
    for (;;) {
        errno = 0;
        auto* row = readdir(dir.get());
        if (!row) {
            if (errno) throw std::runtime_error("source_io");
            break;
        }
        std::string_view name(row->d_name);
        if (name == "." || name == "..") continue;
        detail::validate(name);
        result.emplace_back(name);
        if (!folded.insert(detail::fold(result.back())).second)
            throw std::runtime_error("duplicate_name");
    }
    std::sort(result.begin(), result.end());
    return result;
}

constexpr int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
int child(int dir, const std::string& name) {
    struct stat st;
    if (fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW))
        throw std::runtime_error("source_io");
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
        throw std::runtime_error("not_regular_file");
    return openat(dir, name.c_str(), flags);
}

// macOS may silently case-fold a direct openat lookup.
bool descend_exact(Handle& file, const std::string& name) {
    auto entries = names(file.fd);
    if (!std::binary_search(entries.begin(), entries.end(), name)) return false;
    file.descend(child(file.fd, name));
    return true;
}

bool same_file(const struct stat& initial, const struct stat& current) {
    auto same = [](timespec a, timespec b) {
        return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
    };
    return initial.st_dev == current.st_dev && initial.st_ino == current.st_ino &&
           initial.st_size == current.st_size &&
#ifdef __APPLE__
           same(initial.st_mtimespec, current.st_mtimespec) &&
           same(initial.st_ctimespec, current.st_ctimespec);
#else
           same(initial.st_mtim, current.st_mtim) && same(initial.st_ctim, current.st_ctim);
#endif
}

// Both lookups and directory enumeration use the same exact-name union.
// Identical names select the patch. Case-only aliases remain ambiguous.
struct Location {
    int selected, lower = -1;
};

std::map<std::string, Location> merged_names(int patch, int app) {
    std::map<std::string, Location> index;
    std::set<std::string> folded;
    for (const auto& name : names(patch)) {
        index.emplace(name, Location{patch});
        folded.insert(detail::fold(name));
    }
    for (const auto& name : names(app)) {
        auto [it, inserted] = index.emplace(name, Location{app});
        if (!inserted) it->second.lower = app;
        else if (folded.contains(detail::fold(name))) throw std::runtime_error("duplicate_name");
    }
    return index;
}

class Directory final : public Tree {
    Handle root;
    std::optional<Handle> modules, lower;

    // Only these root entries are supplied exclusively by source.
    static bool from_source(std::string_view path) {
        auto name = path.substr(0, path.find('/'));
        return name == "eboot.bin" || name == "sce_module";
    }
    int base(std::string_view path) const {
        return modules && from_source(path) ? modules->fd : root.fd;
    }

    // app0 defines the visible names. A matching application library takes
    // its bytes from source, with the same exact-name checks as an asset.
    // Scan the source directory at most once per listing.
    struct SplitLibraries {
        std::optional<Handle> dir;
        std::vector<std::string> files;

        void select(int source, std::string_view parent, Handle& file, Entry& item) {
            if ((parent != "Media/Modules" && parent != "Media/Plugins") ||
                item.directory || item.name.size() <= 4 || !item.name.ends_with(".prx"))
                return;
            if (!dir) {
                dir.emplace(dup(source));
                const std::string folder(parent.substr(parent.find('/') + 1));
                if (descend_exact(*dir, "Media") && descend_exact(*dir, folder))
                    files = names(dir->fd);
            }
            if (!std::binary_search(files.begin(), files.end(), item.name)) return;
            file.descend(child(dir->fd, item.name));
            item = attributes(file.fd, std::move(item.name));
            if (item.directory) throw std::runtime_error("not_regular_file");
        }
    };

    std::optional<Entry> resolve(Handle& file, std::string_view path,
                                 std::optional<Handle>* inherited = nullptr) const {
        detail::validate(path);
        const auto parent = path.substr(0, path.rfind('/'));
        std::optional<Handle> app;
        if (lower) app.emplace(dup(lower->fd));
        std::string name;
        while (!path.empty()) {
            auto slash = path.find('/');
            name = path.substr(0, slash);
            if (app) {
                auto entries = merged_names(file.fd, app->fd);
                auto it = entries.find(name);
                if (it == entries.end()) return {};
                const auto location = it->second;
                file.descend(child(location.selected, name));
                // Only two directories merge. A patch file hides the entire
                // lower subtree, even when the caller requests a deeper path.
                if (location.lower != -1 && attributes(file.fd, name).directory) {
                    app->descend(child(location.lower, name));
                    if (!attributes(app->fd, name).directory) app.reset();
                } else app.reset();
            } else if (!descend_exact(file, name)) return {};
            if (slash == path.npos) break;
            if (lower && !attributes(file.fd, name).directory) return {};
            path.remove_prefix(slash + 1);
        }
        if (inherited && app) inherited->emplace(dup(app->fd));
        auto item = attributes(file.fd, name);
        if (modules) SplitLibraries{}.select(modules->fd, parent, file, item);
        return item;
    }

public:
    struct Pinned {
        const Directory& directory;
        std::string path;
        Handle file;
        struct stat initial{};

        Pinned(const Directory& owner, std::string_view name, uint64_t expected)
            : directory(owner), path(name), file(dup(owner.base(path))) {
            auto item = directory.resolve(file, path);
            if (!item) throw std::runtime_error("missing_path");
            if (item->directory) throw std::runtime_error("not_regular_file");
            if (fstat(file.fd, &initial)) throw std::runtime_error("source_io");
            if (item->size != expected || uint64_t(initial.st_size) != expected)
                throw std::runtime_error("source_changed");
        }
        void verify() const {
            // Recheck all path components including case collisions and split
            // routing. A renamed file can still be read through its old fd.
            Handle named(dup(directory.base(path)));
            auto item = directory.resolve(named, path);
            struct stat current, resolved;
            if (!item || item->directory) throw std::runtime_error("source_changed");
            if (fstat(named.fd, &resolved) || fstat(file.fd, &current))
                throw std::runtime_error("source_io");
            if (!same_file(initial, current) || !same_file(initial, resolved))
                throw std::runtime_error("source_changed");
        }
    };

    struct Run final : detail::DirectoryRun {
        Pinned pin;
        size_t calls{}, bytes{};

        Run(const Directory& owner, std::string_view name, uint64_t expected)
            : pin(owner, name, expected) {}
        Bytes read(uint64_t offset, size_t count) override {
            detail::bounds(pin.initial.st_size, offset, count);
            if (calls >= max_reads || count > max_bytes - bytes)
                throw std::runtime_error("directory_run_limit");
            ++calls;
            bytes += count;
            return read_file(pin.file.fd, offset, count);
        }
        void verify() const override { pin.verify(); }
    };

    explicit Directory(int fd) : root(dup(fd)) {}
    enum class Layout { split, overlay };
    Directory(int app, int other, Layout layout) : Directory(layout == Layout::overlay ? other : app) {
        if (layout == Layout::overlay) {
            lower.emplace(dup(app));
            return;
        }
        modules.emplace(dup(other));
        for (const auto& name : names(root.fd))
            if (from_source(detail::fold(name))) throw std::runtime_error("duplicate_name");
        auto entry = stat("eboot.bin"), libs = stat("sce_module");
        if (!entry || entry->directory || !libs || !libs->directory)
            throw std::runtime_error("invalid_split_source");
    }
    std::optional<Entry> stat(std::string_view path) const override {
        Handle file(dup(base(path)));
        return resolve(file, path);
    }
    std::vector<Entry> list(std::string_view path) const override {
        Handle dir(dup(base(path)));
        std::optional<Handle> app;
        if (!resolve(dir, path, &app)) throw std::runtime_error("missing_path");
        std::vector<Entry> entries;
        if (app) {
            for (const auto& [name, location] : merged_names(dir.fd, app->fd)) {
                Handle file(child(location.selected, name));
                entries.push_back(attributes(file.fd, name));
            }
            return entries;
        }
        SplitLibraries libraries;
        for (const auto& name : names(dir.fd)) {
            if (modules && path.empty() && from_source(detail::fold(name)))
                throw std::runtime_error("duplicate_name");
            Handle file(child(dir.fd, name));
            auto item = attributes(file.fd, name);
            if (modules) libraries.select(modules->fd, path, file, item);
            entries.push_back(std::move(item));
        }
        if (modules && path.empty()) {
            for (auto name : {"eboot.bin", "sce_module"})
                if (auto item = stat(name)) entries.push_back(*item);
            std::ranges::sort(entries, {}, &Entry::name);
        }
        return entries;
    }
    Bytes read(std::string_view path, uint64_t at, size_t count) const override {
        Handle file(dup(base(path)));
        auto item = resolve(file, path);
        if (!item) throw std::runtime_error("missing_path");
        if (item->directory) throw std::runtime_error("not_regular_file");
        detail::bounds(item->size, at, count);
        return read_file(file.fd, at, count);
    }
};

std::optional<PackageVersions> versions_for(int fd, uint64_t size, const std::filesystem::path& path,
                                            std::string_view magic) try {
    struct stat initial, current, named;
    if (fstat(fd, &initial) || uint64_t(initial.st_size) != size) return {};
    auto result = detail::package_versions({size, [&](uint64_t at, size_t length) {
        detail::bounds(size, at, length);
        return read_file(fd, at, length);
    }}, magic);
    if (fstat(fd, &current) || lstat(path.c_str(), &named) ||
        !same_file(initial, current) || !same_file(initial, named)) return {};
    return result;
} catch (const std::runtime_error&) {
    // Invalid optional metadata must not replace the original refusal.
    return {};
}

Bytes snapshot(int fd, uint64_t size, const std::filesystem::path& path,
               std::optional<PackageVersions>* versions = nullptr) {
    // Identify package containers before allocating a standalone image.
    if (size >= 4) {
        const auto prefix = read_file(fd, 0, 4);
        const auto magic = detail::View{prefix}.text(0, 4);
        const bool fih = magic == "\x7f" "FIH";
        if (fih || magic == "\x7f" "LIH") {
            if (versions) *versions = versions_for(fd, size, path, magic);
            throw std::runtime_error(fih ? "unsupported_fih_package" : "unsupported_lih_package");
        }
    }
    if (size > snapshot_limit) throw std::runtime_error("file_too_large");
    return read_file(fd, 0, size);
}
}

std::unique_ptr<detail::DirectoryRun> detail::open_directory_run(
        const Tree& tree, std::string_view path, uint64_t expected_size) {
    const auto* directory = dynamic_cast<const Directory*>(&tree);
    if (!directory) return {};
    return std::make_unique<Directory::Run>(*directory, path, expected_size);
}

Bytes read_snapshot(const Tree& tree, std::string_view path, uint64_t size,
                    const std::function<void(size_t)>& progress) {
    if (size > snapshot_limit) throw std::runtime_error("file_too_large");
    std::optional<Directory::Pinned> pin;
    if (auto directory = dynamic_cast<const Directory*>(&tree))
        pin.emplace(*directory, path, size);

    auto read = [&](uint64_t offset) {
        const auto count = std::min<uint64_t>(64u << 20, size - offset);
        auto part = pin ? read_file(pin->file.fd, offset, count) : tree.read(path, offset, count);
        if (part.size() != count) throw std::runtime_error("short_module_read");
        if (progress) progress(offset + count);
        return part;
    };
    auto result = read(0);
    result.reserve(size);
    while (result.size() < size) {
        auto part = read(result.size());
        result.insert(result.end(), part.begin(), part.end());
    }
    if (pin) pin->verify();
    return result;
}

struct ImageFile::State {
    std::filesystem::path path;
    Handle file;
    struct stat initial;

    explicit State(const std::filesystem::path& source)
        : path(source), file(open(path.c_str(), flags)) {
        if (fstat(file.fd, &initial)) throw std::runtime_error("source_io");
        if (!S_ISREG(initial.st_mode)) throw std::runtime_error("not_regular_file");
    }

    void verify() const {
        struct stat current, named;
        if (fstat(file.fd, &current) || lstat(path.c_str(), &named))
            throw std::runtime_error("source_io");
        if (!same_file(initial, current) || !same_file(initial, named))
            throw std::runtime_error("source_changed");
    }
};

ImageFile::ImageFile(const std::filesystem::path& path) : state(std::make_shared<State>(path)) {}

Bytes ImageFile::read(const std::function<void(const Bytes&)>& digest) const {
    state->verify();
    auto bytes = snapshot(state->file.fd, state->initial.st_size, state->path);
    digest(bytes);
    state->verify();
    return bytes;
}

static std::shared_ptr<const Tree> directory_tree(const Handle& file) {
    const auto entries = names(file.fd);
    auto has = [&](const std::string& name) { return std::binary_search(entries.begin(), entries.end(), name); };
    // A dump can also have loose, older files at its root. A unique pair
    // takes priority. Never discover siblings outside the selected directory.
    std::string base, patch;
    for (const auto& name : entries) {
        if (name != "app0" && !(name.size() > 5 && name.ends_with("-app0"))) continue;
        auto pair = [&](const std::string& update) {
            if (!has(update)) return;
            if (!patch.empty()) throw std::runtime_error("ambiguous_patch_source");
            base = name;
            patch = update;
        };
        pair(name + "-patch0-union");
        if (name == "app0") pair("patch0-union");
    }
    if (!patch.empty()) {
        Handle app(child(file.fd, base)), update(child(file.fd, patch));
        if (!attributes(app.fd, base).directory || !attributes(update.fd, patch).directory)
            throw std::runtime_error("invalid_patch_source");
        const auto title = base == "app0" ? std::string{} : base.substr(0, base.size() - 5);
        const auto original = detail::directory_title(Directory(app.fd));
        const auto replacement = detail::directory_title(Directory(update.fd));
        if ((!original.empty() && !replacement.empty() && original != replacement) ||
            (!title.empty() && ((!original.empty() && original != title) ||
                                (!replacement.empty() && replacement != title))))
            throw std::runtime_error("patch_title_mismatch");
        return std::make_shared<Directory>(app.fd, update.fd, Directory::Layout::overlay);
    }
    if (!has("eboot.bin") && !has("sce_sys") && has("app0") && has("source")) {
        Handle app(child(file.fd, "app0")), source(child(file.fd, "source"));
        return std::make_shared<Directory>(app.fd, source.fd, Directory::Layout::split);
    }
    return std::make_shared<Directory>(file.fd);
}

std::shared_ptr<const Tree> open_directory(const std::filesystem::path& path) {
    return directory_tree(Handle(open(path.c_str(), flags | O_DIRECTORY)));
}

std::shared_ptr<const Tree> open_tree(const std::filesystem::path& path,
                                     std::optional<PackageVersions>* versions) {
    if (versions) versions->reset();
    Handle file(open(path.c_str(), flags));
    auto item = attributes(file.fd, "");
    if (item.directory) return directory_tree(file);
    return image_tree(snapshot(file.fd, item.size, path, versions));
}

Source detail::whole_files(std::shared_ptr<const Tree> tree) {
    return [tree](std::string_view path) -> std::optional<Bytes> {
        if (path.empty()) throw std::runtime_error("invalid_name");
        auto item = tree->stat(path);
        if (!item) return {};
        return tree->read(path, 0, item->size);
    };
}

Source open_source(const std::filesystem::path& path) {
    return detail::whole_files(open_tree(path));
}
}
