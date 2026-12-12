#include "content/content.hpp"

#include <bit>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <zlib.h>

namespace ps5::content {
namespace {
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

// Minimal PFS subset with one inode block and contiguous extents.
View find_stream(View image) {
    if (image.get<uint64_t>(0) != 2 || image.get<uint64_t>(8) != 0x1332a0b ||
        image.get<uint64_t>(0x40) != 1)
        throw std::runtime_error("unsupported_pfs");
    uint64_t block = image.get<uint32_t>(0x20);
    if (!std::has_single_bit(block) || block < 4096 || block > 1048576)
        throw std::runtime_error("pfs_block_size");
    View table = image.slice(block, block);
    auto extent = [&](uint32_t index) {
        View inode = table.slice(uint64_t(index) * 168, 168);
        auto length = inode.get<uint64_t>(8);
        if (length > block * inode.get<uint32_t>(0x60) ||
            (length > block && inode.get<uint32_t>(0x68) != UINT32_MAX))
            throw std::runtime_error("unsupported_extent");
        return image.slice(block * inode.get<uint32_t>(0x64), length);
    };
    auto lookup = [](View dir, uint32_t type, std::string_view suffix) {
        std::optional<uint32_t> found;
        for (size_t at = 0; at < dir.data.size();) {
            auto size = dir.get<uint32_t>(at + 12);
            if (!size) break;
            if (size < 16) throw std::runtime_error("pfs_directory");
            auto row = dir.slice(at, size);
            if (row.get<uint32_t>(4) == type &&
                row.text(16, row.get<uint32_t>(8)).ends_with(suffix)) {
                if (found) throw std::runtime_error("ambiguous_stream");
                found = row.get<uint32_t>(0);
            }
            at += size;
        }
        if (!found) throw std::runtime_error("missing_stream");
        return *found;
    };
    auto root = extent(lookup(extent(0), 3, "uroot"));
    return extent(lookup(root, 2, ".exfat"));
}

// Read only requested logical intervals through the PFSC block index.
struct Stream {
    View stream;
    uint64_t block, length;
    std::vector<uint64_t> offsets;

    explicit Stream(View raw) : stream(raw), block(raw.get<uint64_t>(16)),
                                length(raw.get<uint64_t>(40)) {
        if (raw.text(0, 4) != "PFSC" || !std::has_single_bit(block) ||
            block < 4096 || block > 1048576 || !length || length > (1ull << 32) ||
            length % block)
            throw std::runtime_error("unsupported_pfsc");
        auto index = raw.slice(raw.get<uint64_t>(24), (1 + length / block) * 8);
        for (size_t i = 0; i <= length / block; ++i) {
            auto at = index.get<uint64_t>(8 * i);
            if (at > raw.data.size() || (!i && at != raw.get<uint64_t>(32)) ||
                (i && (at <= offsets.back() || at - offsets.back() > block)))
                throw std::runtime_error("pfsc_index");
            offsets.push_back(at);
        }
        if (offsets.back() != raw.data.size()) throw std::runtime_error("pfsc_terminal");
    }

    Bytes read(uint64_t at, uint64_t count) const {
        if (at > length || count > length - at || count > (64 << 20))
            throw std::runtime_error("pfsc_range");
        Bytes out(count), temp(block);
        for (size_t done = 0; done < count;) {
            auto i = at / block;
            View data = stream.slice(offsets[i], offsets[i+1] - offsets[i]);
            if (data.data.size() != block) {
                uLongf size = block;
                uLong compressed = data.data.size();
                if (uncompress2(temp.data(), &size, data.data.data(), &compressed) != Z_OK ||
                    size != block || compressed != data.data.size())
                    throw std::runtime_error("pfsc_inflate");
                data = View{temp};
            }
            auto n = std::min(block - at % block, count - done);
            std::memcpy(out.data() + done, data.data.data() + at % block, n);
            at += n;
            done += n;
        }
        return out;
    }
};

struct File { uint64_t offset, size; };
using Files = std::map<std::string, File, std::less<>>;

Files root_files(const Stream& stream) {
    auto header = stream.read(0, 512);
    View boot{header};
    unsigned s = header[108], c = header[109];
    if (boot.text(3, 8) != "EXFAT   " || s < 9 || s > 12 || s+c > 25 ||
        boot.get<uint64_t>(72) > stream.length >> s)
        throw std::runtime_error("exfat_geometry");
    uint64_t volume = boot.get<uint64_t>(72) << s;
    uint64_t heap = uint64_t(boot.get<uint32_t>(88)) << s;
    uint64_t cluster = 1ull << (s+c);
    auto clusters = boot.get<uint32_t>(92);
    if (heap > volume || clusters > (volume - heap) / cluster)
        throw std::runtime_error("exfat_heap");
    auto offset = [&](uint32_t first, uint64_t size) {
        if (first < 2 || first-2 >= clusters || size > (clusters - (first-2)) * cluster)
            throw std::runtime_error("exfat_range");
        return heap + (first-2) * cluster;
    };
    auto root = stream.read(offset(boot.get<uint32_t>(96), cluster), cluster);
    View dir{root};
    Files files;
    for (size_t at = 0; at < root.size(); at += 32) {
        if (!root[at]) return files;
        if (root[at] != 0x85) continue;
        size_t len = (1 + root[at+1]) * 32;
        View set = dir.slice(at, len);
        uint16_t sum = 0;
        for (size_t j = 0; j < len; ++j)
            if (j != 2 && j != 3) sum = std::rotr(sum, 1) + set.data[j];
        if (len < 64 || sum != set.get<uint16_t>(2) || set.get<uint8_t>(32) != 0xc0)
            throw std::runtime_error("exfat_directory");
        at += len - 32;
        if (set.get<uint16_t>(4) & 0x10) continue;
        // Each File Name entry carries 15 UTF-16 code units after its two-byte header.
        const size_t n = set.get<uint8_t>(35);
        if (!n || len != 64 + 32 * ((n + 14) / 15))
            throw std::runtime_error("exfat_name");
        std::string name;
        for (size_t record = 64; record < len; record += 32) {
            if (set.get<uint8_t>(record) != 0xc1) throw std::runtime_error("exfat_name");
            for (size_t j = 0; j < 15 && name.size() < n; ++j) {
                auto ch = set.get<uint16_t>(record + 2 + 2*j);
                if (!ch || ch > 127) throw std::runtime_error("exfat_unicode");
                name += char(ch);
            }
        }
        auto size = set.get<uint64_t>(56);
        if (!size) continue;
        if (set.get<uint8_t>(33) != 3 || set.get<uint64_t>(40) != size)
            throw std::runtime_error("unsupported_exfat_chain");
        if (!files.emplace(name, File{offset(set.get<uint32_t>(52), size), size}).second)
            throw std::runtime_error("duplicate_root_file");
    }
    throw std::runtime_error("unsupported_root_chain");
}
}

Source open_image(Bytes image) {
    auto owner = std::make_shared<const Bytes>(std::move(image));
    Stream stream(find_stream({*owner}));
    auto files = root_files(stream);
    // Keep the immutable backing store alive for the span in Stream.
    return [owner, stream = std::move(stream), files = std::move(files)]
           (std::string_view name) -> std::optional<Bytes> {
        auto it = files.find(name);
        if (it == files.end()) return std::nullopt;
        return stream.read(it->second.offset, it->second.size);
    };
}
}
