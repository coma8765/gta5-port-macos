#include "cold_cache.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

namespace ps5::cpu::cold::cache {
namespace {
using Digest = std::array<uint8_t, CC_SHA256_DIGEST_LENGTH>;
using Bytes = std::span<const uint8_t>;
using Recipes = std::span<const Recipe>;
constexpr char directory[] = "arm-recipes-v1", pending[] = ".pending";
constexpr char hex[] = "0123456789abcdef";
constexpr uint64_t magic = 0x3150434552355350; // PS5RECP1
struct Header {
    uint64_t format;
    Key key;
    uint32_t count, reserved;
    Digest payload;
};
struct Record { Recipe recipe; Digest dependency; };
static_assert(std::endian::native == std::endian::little &&
              std::has_unique_object_representations_v<Header> && sizeof(Header) == 144 &&
              std::has_unique_object_representations_v<Record> && sizeof(Record) == 44);

Digest digest(const void* data, size_t size) {
    Digest result{};
    CC_SHA256(data, static_cast<CC_LONG>(size), result.data());
    return result;
}

std::string name(const Key& key) {
    std::string file = "entry-";
    for (const auto byte : digest(&key, sizeof(key))) {
        file += hex[byte >> 4];
        file += hex[byte & 15];
    }
    return file;
}

struct File {
    int fd{-1};
    explicit File(int value) : fd(value) {}
    File(File&& other) : fd(std::exchange(other.fd, -1)) {}
    ~File() { if (fd >= 0) close(fd); }
    bool lock(int mode) const { return flock(fd, mode | LOCK_NB) == 0; }
};

struct Pinned final : Lease {
    File file;
    explicit Pinned(File&& held) : file(std::move(held)) {}
};

bool safe(int fd, struct stat& st) {
    return fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
           !(st.st_mode & 0077) && st.st_nlink == 1;
}

constexpr int read_flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;

bool transfer(int fd, void* data, size_t size, bool writing) {
    auto cursor = static_cast<uint8_t*>(data);
    while (size) {
        auto count = writing ? write(fd, cursor, size) : read(fd, cursor, size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        cursor += count;
        size -= count;
    }
    return true;
}

// The only supported dependency is one contiguous register-only loop.
// These bounds never substitute for the compiler's own decode and proof.
bool dependency(Bytes rx, Recipe hint, Digest& hash) {
    if (hint.kind != Kind::register_loop || hint.offset >= rx.size() ||
        !hint.size || hint.size > 16*15 || hint.size > rx.size() - hint.offset) return false;
    hash = digest(rx.data() + hint.offset, hint.size);
    return true;
}

Status read_file(Result& result, int dir, const char* file, const Key& key, Bytes rx) {
    File input(openat(dir, file, read_flags));
    if (input.fd < 0) return errno == ENOENT ? Status::missing : Status::io;
    struct stat st{};
    if (!safe(input.fd, st)) return Status::io;
    if (!input.lock(LOCK_SH)) return Status::busy;
    Header header{};
    ++result.reads;
    if (!transfer(input.fd, &header, sizeof(header), false)) return Status::corrupt;
    if (header.format != magic || header.reserved || std::memcmp(&header.key, &key, sizeof(key)))
        return Status::incompatible;
    if (!header.count || header.count > max_recipes ||
        st.st_size != sizeof(header) + header.count * sizeof(Record)) return Status::corrupt;
    std::vector<Record> entries(header.count);
    const auto size = entries.size() * sizeof(Record);
    if (!transfer(input.fd, entries.data(), size, false) || digest(entries.data(), size) != header.payload)
        return Status::corrupt;
    auto lease = std::make_shared<Pinned>(std::move(input));
    lease->recipes.reserve(entries.size());
    for (const auto& record : entries) {
        Digest hash{};
        if (!dependency(rx, record.recipe, hash) || hash != record.dependency ||
            (!lease->recipes.empty() && lease->recipes.back().offset >= record.recipe.offset))
            return Status::invalid;
        lease->recipes.push_back(record.recipe);
    }
    result.records = header.count;
    result.bytes = static_cast<uint32_t>(st.st_size);
    result.lease = std::move(lease);
    return Status::hit;
}

// Writers hold the directory lock through rename. A live lease has a
// shared file lock even after its lookup releases the directory lock.
Status publish(Result& result, int dir, const char* file) {
    struct Candidate { std::string name; timespec changed; };
    std::vector<Candidate> files;
    bool replacing = false;
    File duplicate(dup(dir));
    if (duplicate.fd < 0) return Status::io;
    auto scan = std::unique_ptr<DIR, decltype(&closedir)>(fdopendir(duplicate.fd), closedir);
    if (!scan) return Status::io;
    duplicate.fd = -1; // closedir now owns the descriptor.
    for (;;) {
        errno = 0;
        auto* entry = readdir(scan.get());
        if (!entry) {
            if (errno) return Status::io;
            break;
        }
        std::string_view item(entry->d_name);
        if (item.size() != 70 || !item.starts_with("entry-") ||
            item.find_first_not_of(hex, 6) != std::string_view::npos) continue;
        struct stat st{};
        if (fstatat(dir, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) ||
            files.size() == max_entries) return Status::io;
        files.push_back({entry->d_name, st.st_mtimespec});
        replacing |= item == file;
    }
    if (replacing) {
        File target(openat(dir, file, read_flags));
        struct stat st{};
        if (!safe(target.fd, st)) return Status::io;
        if (!target.lock(LOCK_EX)) return Status::busy;
    } else if (files.size() == max_entries) {
        std::ranges::sort(files, [](const auto& a, const auto& b) {
            return std::pair(a.changed.tv_sec, a.changed.tv_nsec) <
                   std::pair(b.changed.tv_sec, b.changed.tv_nsec);
        });
        for (const auto& candidate : files) {
            File victim(openat(dir, candidate.name.c_str(), read_flags));
            struct stat st{};
            if (!safe(victim.fd, st)) return Status::io;
            if (!victim.lock(LOCK_EX)) continue;
            if (unlinkat(dir, candidate.name.c_str(), 0)) return Status::io;
            ++result.evicted;
            break;
        }
        if (!result.evicted) return Status::busy;
    }
    return renameat(dir, pending, dir, file) == 0 ? Status::stored : Status::io;
}

Status write_file(Result& result, int dir, const char* file, const Key& key, Bytes rx, Recipes completed) {
    if (completed.empty() || completed.size() > max_recipes) return Status::invalid;
    std::vector<Record> entries;
    entries.reserve(completed.size());
    for (auto recipe : completed) {
        Record item{recipe};
        if (!dependency(rx, recipe, item.dependency)) return Status::invalid;
        entries.push_back(item);
    }
    std::ranges::sort(entries, {}, [](const auto& r) { return r.recipe.offset; });
    for (size_t i = 1; i < entries.size(); ++i)
        if (entries[i-1].recipe.offset == entries[i].recipe.offset) return Status::invalid;
    const auto size = entries.size() * sizeof(Record);
    Header header{magic, key, static_cast<uint32_t>(entries.size()), 0, digest(entries.data(), size)};
    // A killed writer can leave only this private staging name.
    if (unlinkat(dir, pending, 0) && errno != ENOENT) return Status::io;
    File out(openat(dir, pending, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (out.fd < 0) return Status::io;
    Status status = Status::io;
    ++result.writes;
    if (transfer(out.fd, &header, sizeof(header), true) && transfer(out.fd, entries.data(), size, true) &&
        !fsync(out.fd)) status = publish(result, dir, file);
    if (status == Status::stored) {
        result.records = header.count;
        result.bytes = static_cast<uint32_t>(sizeof(header) + size);
    } else unlinkat(dir, pending, 0);
    return status;
}

Status access(Result& result, const Key& key, Bytes rx, Recipes completed) {
    if (!enabled()) return Status::disabled;
    const auto* root = std::getenv("PS5_ARM_CACHE_ROOT");
    const auto& d = key.descriptor;
    if (key.host != capabilities || key.revision != emitter_revision || key.reserved ||
        d.ownership != arm_native::Ownership::owner || !d.compatible(capabilities)) return Status::incompatible;
    if (rx.size() != d.image.size || digest(rx.data(), rx.size()) != d.image.sha256) return Status::image;
    File base(open(root, read_flags | O_DIRECTORY));
    struct stat st{};
    if (base.fd < 0 || fstat(base.fd, &st) || st.st_uid != geteuid() || (st.st_mode & 0022)) return Status::io;
    if (result.writing && mkdirat(base.fd, directory, 0700) && errno != EEXIST) return Status::io;
    File dir(openat(base.fd, directory, read_flags | O_DIRECTORY));
    if (dir.fd < 0) return errno == ENOENT ? Status::missing : Status::io;
    if (fstat(dir.fd, &st) || st.st_uid != geteuid() || (st.st_mode & 0077)) return Status::io;
    if (!dir.lock(result.writing ? LOCK_EX : LOCK_SH)) return Status::busy;
    auto file = name(key);
    return result.writing ? write_file(result, dir.fd, file.c_str(), key, rx, completed) :
                            read_file(result, dir.fd, file.c_str(), key, rx);
}

Result run(const Key& key, Bytes rx, Recipes completed, bool writing) {
    const auto begin = std::chrono::steady_clock::now();
    Result result;
    result.writing = writing;
    result.status = access(result, key, rx, completed);
    result.elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - begin).count();
    return result;
}
}

bool enabled() {
    const auto* cold = std::getenv("PS5_EXPERIMENT_ARM_COLD");
    const auto* root = std::getenv("PS5_ARM_CACHE_ROOT");
    const auto* mode = std::getenv("PS5_ARM_COLD_CASE");
    return cold && std::string_view(cold) == "1" && root && *root == '/' &&
           (!mode || std::string_view(mode) == "warm");
}

Result load(const Key& key, Bytes rx) { return run(key, rx, {}, false); }
Result store(const Key& key, Bytes rx, Recipes completed) { return run(key, rx, completed, true); }

void Result::report() const {
    static constexpr const char* names[]{"disabled","missing","incompatible","image","invalid",
                                         "corrupt","busy","io","hit","stored"};
    std::fprintf(stderr, "ARM_RECIPE phase=%s status=%s reads=%u writes=%u records=%u "
                 "metadata_bytes=%u elapsed_ns=%llu evicted=%u\n",
                 writing ? "store" : "load", names[static_cast<unsigned>(status)], reads, writes, records, bytes,
                 elapsed_ns, evicted);
}
}
