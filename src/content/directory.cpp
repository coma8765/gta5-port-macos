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

class Directory final : public Tree {
    Handle root;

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
    explicit Directory(int fd) : root(dup(fd)) {}
    std::optional<Entry> stat(std::string_view path) const override {
        Handle file(dup(root.fd));
        return resolve(file, path);
    }
    std::vector<Entry> list(std::string_view path) const override {
        Handle dir(dup(root.fd));
        if (!resolve(dir, path)) throw std::runtime_error("missing_path");
        std::vector<Entry> entries;
        for (const auto& name : names(dir.fd)) {
            Handle file(child(dir.fd, name));
            entries.push_back(attributes(file.fd, name));
        }
        return entries;
    }
    Bytes read(std::string_view path, uint64_t at, size_t count) const override {
        Handle file(dup(root.fd));
        auto item = resolve(file, path);
        if (!item) throw std::runtime_error("missing_path");
        if (item->directory) throw std::runtime_error("not_regular_file");
        detail::bounds(item->size, at, count);
        return read_file(file.fd, at, count);
    }
};

Bytes snapshot(int fd, const Entry& item) {
    if (item.directory) throw std::runtime_error("not_regular_file");
    if (item.size > (256 << 20)) throw std::runtime_error("file_too_large");
    return read_file(fd, 0, item.size);
}
}

Bytes read_image(const std::filesystem::path& path) {
    Handle file(open(path.c_str(), flags));
    return snapshot(file.fd, attributes(file.fd, ""));
}

std::shared_ptr<const Tree> open_tree(const std::filesystem::path& path) {
    Handle file(open(path.c_str(), flags));
    auto item = attributes(file.fd, "");
    if (item.directory) return std::make_shared<Directory>(file.fd);
    return image_tree(snapshot(file.fd, item));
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
