#pragma once
#include "ps5/content.hpp"

#include <bit>
#include <cstring>
#include <span>
#include <stdexcept>

namespace ps5::content::detail {
inline void validate(std::string_view path) {
    if (path.empty()) return;
    if (path.size() > 4096 || path.find_first_of("\\\0", 0, 2) != path.npos)
        throw std::runtime_error("invalid_name");
    for (unsigned depth = 0;; ++depth) {
        auto i = path.find('/');
        auto name = path.substr(0, i);
        if (depth >= 64 || name.empty() || name == "." || name == "..")
            throw std::runtime_error("invalid_name");
        if (i == path.npos) break;
        path.remove_prefix(i + 1);
    }
}

// Reject ASCII case aliases on both adapters. Non-ASCII paths use exact
// UTF-8 bytes, with no locale-sensitive normalization at the guest boundary.
inline std::string fold(std::string name) {
    for (char& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return name;
}

inline void bounds(uint64_t size, uint64_t at, uint64_t count) {
    if (at > size || count > size - at) throw std::runtime_error("file_range");
    if (count > (64 << 20)) throw std::runtime_error("file_too_large");
}

inline void utf8(std::string& name, uint32_t ch) {
    if (ch < 128) {
        name += char(ch);
        return;
    }
    int bits = ch < 0x800 ? 6 : ch < 0x10000 ? 12 : 18;
    name += char((bits == 6 ? 0xc0 : bits == 12 ? 0xe0 : 0xf0) | (ch >> bits));
    for (bits -= 6; bits >= 0; bits -= 6) name += char(0x80 | ((ch >> bits) & 63));
}

struct View {
    std::span<const uint8_t> data;
    View slice(uint64_t at, uint64_t count) const {
        if (at > data.size() || count > data.size() - at)
            throw std::runtime_error("image_truncated");
        return {data.subspan(at, count)};
    }
    template<class T> T get(size_t at) const {
        static_assert(std::endian::native == std::endian::little);
        T v;
        std::memcpy(&v, slice(at, sizeof v).data.data(), sizeof v);
        return v;
    }
    std::string_view text(size_t at, size_t n) const {
        return {reinterpret_cast<const char*>(slice(at, n).data.data()), n};
    }
};

// A caller may stage a bounded series of reads while the Tree lives.
// Call verify() before publishing any result. Only directories support
// pinning; other adapters keep their existing per-read semantics.
struct DirectoryRun {
    static constexpr size_t max_reads = 4096, max_bytes = 4u << 20;
    virtual ~DirectoryRun() = default;
    virtual Bytes read(uint64_t offset, size_t count) = 0;
    virtual void verify() const = 0;
};
std::unique_ptr<DirectoryRun> open_directory_run(const Tree&, std::string_view path, uint64_t expected_size);

struct Volume {
    uint64_t length;
    std::function<Bytes(uint64_t, size_t)> read;
};
PackageVersions package_versions(const Volume& volume, std::string_view magic);
std::shared_ptr<const Tree> exfat(Volume volume);
Source whole_files(std::shared_ptr<const Tree> tree);
std::string directory_title(const Tree& tree);
}
