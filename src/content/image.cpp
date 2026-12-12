#include "internal.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <set>
#include <zlib.h>

namespace ps5::content {
namespace {
using detail::View;

// Unsigned D32 inode layout and PFSC header cross-checked with PSBrew/MkPFS.
// A file is either a contiguous run (second pointer = -1) or direct blocks.
class Pfs {
    View image;
    uint64_t block, tables, inodes;
    std::set<uint32_t> visited;
    std::optional<uint32_t> stream;

    View extent(uint32_t number, Bytes& scratch) const {
        uint64_t per = block / 168;
        if (number >= inodes || number / per >= tables) throw std::runtime_error("pfs_inode");
        View inode = image.slice((1 + number / per) * block + number % per * 168, 168);
        auto length = inode.get<uint64_t>(8);
        auto count = inode.get<uint32_t>(0x60);
        if (!length || length > block * count || length <= block * (count - 1))
            throw std::runtime_error("unsupported_extent");
        auto pointer = [&](unsigned i) {
            auto index = inode.get<uint32_t>(0x64 + 4 * i);
            if (index <= tables) throw std::runtime_error("pfs_block");
            return index * block;
        };
        if (count == 1 || inode.get<uint32_t>(0x68) == UINT32_MAX)
            return image.slice(pointer(0), length);
        if (count > 12) throw std::runtime_error("unsupported_extent");
        std::set<uint64_t> used;
        for (unsigned i = 0; i < count; ++i) {
            auto offset = pointer(i);
            if (!used.insert(offset).second) throw std::runtime_error("pfs_block");
            auto part = image.slice(offset, std::min(block, length - i * block));
            scratch.insert(scratch.end(), part.data.begin(), part.data.end());
        }
        return {scratch};
    }

    void walk(uint32_t number, unsigned depth) {
        if (depth > 64 || !visited.insert(number).second) throw std::runtime_error("pfs_cycle");
        Bytes scratch;
        auto dir = extent(number, scratch);
        std::set<std::string_view> names;
        for (size_t at = 0; at < dir.data.size();) {
            auto size = dir.get<uint32_t>(at + 12);
            if (!size) {
                at += block - at % block;
                continue;
            }
            if (size < 16 || size > block - at % block) throw std::runtime_error("pfs_directory");
            auto row = dir.slice(at, size);
            at += size;
            auto type = row.get<uint32_t>(4);
            if (type == 4 || type == 5) continue; // . and ..
            auto name = row.text(16, row.get<uint32_t>(8));
            if (name.empty() || name.find('/') != name.npos) throw std::runtime_error("pfs_directory");
            detail::validate(name);
            if (!names.insert(name).second) throw std::runtime_error("duplicate_name");
            auto child = row.get<uint32_t>(0);
            if (type == 3 && (depth || name == "uroot")) walk(child, depth + 1);
            if (depth && type == 2 && name.ends_with(".exfat")) {
                if (stream) throw std::runtime_error("ambiguous_stream");
                stream = child;
            }
        }
    }

public:
    explicit Pfs(View input) : image(input), block(image.get<uint32_t>(0x20)),
        tables(image.get<uint64_t>(0x40)), inodes(image.get<uint64_t>(0x30)) {
        if (image.get<uint64_t>(0) != 2 || image.get<uint64_t>(8) != 0x1332a0b ||
            (image.get<uint16_t>(0x1c) & 7) || !tables || !inodes)
            throw std::runtime_error("unsupported_pfs");
        if (!std::has_single_bit(block) || block < 4096 || block > 1048576)
            throw std::runtime_error("pfs_block_size");
        if (tables >= image.data.size() / block || inodes > tables * (block / 168))
            throw std::runtime_error("image_truncated");
        walk(0, 0);
    }

    View find(Bytes& scratch) const {
        if (!stream) throw std::runtime_error("missing_stream");
        return extent(*stream, scratch);
    }
};

class Stream {
    Bytes image, fragments;
    View raw;
    uint64_t block;
    std::vector<uint64_t> offsets;
    struct Cached {
        uint64_t index = UINT64_MAX;
        Bytes bytes;
    };
    std::array<Cached, 8> cache;
    std::mutex mutex;

    View decode(uint64_t i) {
        View data = raw.slice(offsets[i], offsets[i+1] - offsets[i]);
        if (data.data.size() == block) return data;
        auto& slot = cache[i % cache.size()];
        if (slot.index != i) {
            if (data.data.size() < 2 || (data.data[0] & 15) != Z_DEFLATED)
                throw std::runtime_error("unsupported_pfsc_codec");
            slot.index = UINT64_MAX;
            slot.bytes.resize(block);
            uLongf size = block;
            uLong compressed = data.data.size();
            if (uncompress2(slot.bytes.data(), &size, data.data.data(), &compressed) != Z_OK ||
                size != block || compressed != data.data.size())
                throw std::runtime_error("pfsc_inflate");
            slot.index = i;
        }
        return {slot.bytes};
    }

public:
    const uint64_t length;
    explicit Stream(Bytes bytes) : image(std::move(bytes)), raw(Pfs({image}).find(fragments)),
            block(raw.get<uint64_t>(16)), length(raw.get<uint64_t>(40)) {
        if (raw.text(0, 4) != "PFSC" || !std::has_single_bit(block) ||
            block < 4096 || block > 1048576 || raw.get<uint32_t>(12) != block ||
            !length || length > (1ull << 32) || length % block)
            throw std::runtime_error("unsupported_pfsc");
        if (raw.get<uint32_t>(4) != 0 || raw.get<uint32_t>(8) != 6)
            throw std::runtime_error("unsupported_pfsc_codec");
        auto table = raw.get<uint64_t>(24);
        auto start = raw.get<uint64_t>(32);
        if (table < 48 || table > start || (1 + length / block) * 8 > start - table)
            throw std::runtime_error("pfsc_index");
        auto index = raw.slice(table, (1 + length / block) * 8);
        for (size_t i = 0; i <= length / block; ++i) {
            auto at = index.get<uint64_t>(8 * i);
            if (at > raw.data.size() || (!i && at != start) ||
                (i && (at <= offsets.back() || at - offsets.back() > block)))
                throw std::runtime_error("pfsc_index");
            offsets.push_back(at);
        }
        if (offsets.back() != raw.data.size()) throw std::runtime_error("pfsc_terminal");
    }

    Bytes read(uint64_t at, size_t count) {
        if (at > length || count > length - at || count > (64 << 20))
            throw std::runtime_error("pfsc_range");
        Bytes out(count);
        std::lock_guard lock(mutex);
        for (size_t done = 0; done < count;) {
            auto data = decode(at / block);
            auto n = std::min<uint64_t>(block - at % block, count - done);
            std::memcpy(out.data() + done, data.data.data() + at % block, n);
            at += n;
            done += n;
        }
        return out;
    }
};
}

std::shared_ptr<const Tree> image_tree(Bytes image) {
    auto stream = std::make_shared<Stream>(std::move(image));
    return detail::exfat({stream->length, [stream](uint64_t at, size_t n) {
        return stream->read(at, n);
    }});
}

Source open_image(Bytes image) {
    return detail::whole_files(image_tree(std::move(image)));
}
}
