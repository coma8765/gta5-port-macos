#include "internal.hpp"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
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

class Directory final : public Tree {
    Handle root;
    std::optional<Handle> modules;

    // A split install exports exactly two names from source. Never fall
    // back to the other directory if a lookup fails.
    static bool from_source(std::string_view path) {
        auto name = path.substr(0, path.find('/'));
        return name == "eboot.bin" || name == "sce_module";
    }
    int base(std::string_view path) const {
        return modules && from_source(path) ? modules->fd : root.fd;
    }

    std::optional<Entry> resolve(Handle& file, std::string_view path) const {
        detail::validate(path);
        std::string name;
        while (!path.empty()) {
            auto slash = path.find('/');
            name = path.substr(0, slash);
            // macOS may silently case-fold a direct openat lookup.
            auto entries = names(file.fd);
            if (!std::binary_search(entries.begin(), entries.end(), name)) return {};
            file.descend(child(file.fd, name));
            if (slash == path.npos) break;
            path.remove_prefix(slash + 1);
        }
        return attributes(file.fd, name);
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
    Directory(int app, int source) : Directory(app) {
        modules.emplace(dup(source));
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
        if (!resolve(dir, path)) throw std::runtime_error("missing_path");
        std::vector<Entry> entries;
        for (const auto& name : names(dir.fd)) {
            if (modules && path.empty() && from_source(detail::fold(name)))
                throw std::runtime_error("duplicate_name");
            Handle file(child(dir.fd, name));
            entries.push_back(attributes(file.fd, name));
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

std::optional<PackageVersions> versions_for(int fd, uint64_t size, const std::filesystem::path& path) try {
    struct stat initial, current, named;
    if (fstat(fd, &initial) || uint64_t(initial.st_size) != size) return {};
    auto result = detail::fih_versions({size, [&](uint64_t at, size_t length) {
        detail::bounds(size, at, length);
        return read_file(fd, at, length);
    }});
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
    constexpr std::array<uint8_t, 4> fih{0x7f, 'F', 'I', 'H'};
    constexpr std::array<uint8_t, 4> lih{0x7f, 'L', 'I', 'H'};
    if (size >= fih.size()) {
        const auto magic = read_file(fd, 0, fih.size());
        if (std::ranges::equal(magic, fih)) {
            if (versions) *versions = versions_for(fd, size, path);
            throw std::runtime_error("unsupported_fih_package");
        }
        if (std::ranges::equal(magic, lih)) throw std::runtime_error("unsupported_lih_package");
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
    auto has = [&](const char* name) { return std::binary_search(entries.begin(), entries.end(), name); };
    if (!has("eboot.bin") && !has("sce_sys") && has("app0") && has("source")) {
        Handle app(child(file.fd, "app0")), source(child(file.fd, "source"));
        return std::make_shared<Directory>(app.fd, source.fd);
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
