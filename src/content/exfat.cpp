#include "internal.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace ps5::content::detail {
namespace {
// Microsoft exFAT specification §§3, 4 and 7. The checksum excludes
// VolumeFlags and PercentInUse, which can change independently.
void verify_boot(View boot, size_t sector) {
    if (boot.text(3, 8) != "EXFAT   " || boot.get<uint16_t>(510) != 0xaa55 ||
        boot.get<uint16_t>(104) != 0x0100)
        throw std::runtime_error("exfat_boot");
    uint32_t checksum = 0;
    for (size_t i = 0; i < 11 * sector; ++i)
        if (i != 106 && i != 107 && i != 112)
            checksum = std::rotr(checksum, 1) + boot.data[i];
    for (size_t i = 11 * sector; i < 12 * sector; i += 4)
        if (boot.get<uint32_t>(i) != checksum) throw std::runtime_error("exfat_checksum");
}

std::string filename(View set) {
    size_t length = set.get<uint8_t>(35);
    size_t required = 64 + 32 * ((length + 14) / 15);
    if (!length || set.data.size() < required)
        throw std::runtime_error("exfat_name");
    auto unit = [&](size_t i) {
        if (i >= length) throw std::runtime_error("exfat_unicode");
        size_t record = 64 + 32 * (i / 15);
        if (set.get<uint8_t>(record) != 0xc1) throw std::runtime_error("exfat_name");
        return set.get<uint16_t>(record + 2 + 2 * (i % 15));
    };
    std::string name;
    for (size_t i = 0; i < length; ++i) {
        uint32_t ch = unit(i);
        if (ch < 32 || (ch < 128 && std::string_view("\"*/:<>?\\|").find(char(ch)) != std::string_view::npos))
            throw std::runtime_error("exfat_name");
        if (ch >= 0xd800 && ch <= 0xdfff) {
            auto low = unit(++i);
            if (ch > 0xdbff || low < 0xdc00 || low > 0xdfff)
                throw std::runtime_error("exfat_unicode");
            ch = 0x10000 + ((ch - 0xd800) << 10) + low - 0xdc00;
        }
        utf8(name, ch);
    }
    // Extensions may follow all required File Name entries. Only in-use
    // benign secondary entries are safe to ignore (exFAT §§6.4, 7.8).
    for (size_t at = required; at < set.data.size(); at += 32) {
        auto type = set.get<uint8_t>(at);
        if (type == 0xc1) throw std::runtime_error("exfat_name");
        if ((type & 0xe0) != 0xe0) throw std::runtime_error("unsupported_exfat_secondary");
    }
    validate(name);
    return name;
}

struct Node {
    Entry entry;
    uint64_t initialized{};
    std::vector<uint32_t> chain;
    std::map<std::string, Node, std::less<>> children;
};

class Exfat final : public Tree {
    Volume volume;
    uint64_t heap, cluster;
    Bytes fat, bitmap;
    std::vector<bool> claimed;
    Node root;
    size_t entries = 0;

    void require_allocated(size_t index) const {
        if (!(bitmap[index / 8] & (1u << (index % 8))))
            throw std::runtime_error("exfat_free_cluster");
    }

    // The root has no length field. Follow its FAT chain up to EOC. Other
    // chains must cover exactly DataLength, including uninitialized tails.
    void allocate(Node& node, uint32_t first, bool contiguous, uint64_t size) {
        bool top = &node == &root;
        if (!top && !size) {
            if (first || contiguous) throw std::runtime_error("exfat_size");
            return;
        }
        if (size > claimed.size() * cluster ||
            (node.entry.directory && (size % cluster || size != node.initialized)))
            throw std::runtime_error("exfat_size");
        uint64_t count = (size + cluster - 1) / cluster;
        for (uint32_t c = first;;) {
            if (c < 2 || c - 2 >= claimed.size()) throw std::runtime_error("exfat_range");
            if (!bitmap.empty()) require_allocated(c-2);
            if (claimed[c-2]) throw std::runtime_error("exfat_cycle_or_overlap");
            claimed[c-2] = true;
            node.chain.push_back(c);
            if (contiguous) {
                if (node.chain.size() == count) break;
                ++c;
            } else {
                c = View{fat}.get<uint32_t>(4ull * c);
                if (c == UINT32_MAX) break;
                if (!top && node.chain.size() >= count) throw std::runtime_error("exfat_chain");
            }
        }
        if (!top && node.chain.size() != count) throw std::runtime_error("exfat_chain");
        if (top) node.initialized = node.chain.size() * cluster;
    }

    Bytes contents(const Node& node, uint64_t at, size_t count) const {
        Bytes out(count);
        for (size_t done = 0; done < count && at < node.initialized;) {
            uint64_t pos = heap + (node.chain.at(at / cluster) - 2) * cluster + at % cluster;
            auto n = std::min<uint64_t>({count - done, cluster - at % cluster, node.initialized - at});
            auto part = volume.read(pos, n);
            std::memcpy(out.data() + done, part.data(), n);
            at += n;
            done += n;
        }
        return out;
    }

    // Bootstrap using the active FAT. System entries can follow ordinary
    // files, so reserve them before processing any application allocation.
    void reserve_system(View root_data, unsigned copies, unsigned active) {
        unsigned seen = 0;
        bool upcase = false;
        size_t needed = (claimed.size() + 7) / 8;
        for (size_t at = 0; at < root_data.data.size(); at += 32) {
            auto type = root_data.get<uint8_t>(at);
            if (!type) break;
            if (type == 0x85) {
                at += 32 * root_data.get<uint8_t>(at + 1);
                continue;
            }
            if (type != 0x81 && type != 0x82) continue;
            unsigned id = root_data.get<uint8_t>(at + 1) & 1;
            auto size = root_data.get<uint64_t>(at + 24);
            if (type == 0x81) {
                if (id >= copies || (seen & (1u << id)) || size < needed)
                    throw std::runtime_error("exfat_bitmap");
                seen |= 1u << id;
            } else {
                if (upcase || !size) throw std::runtime_error("exfat_upcase");
                upcase = true;
            }
            Node system;
            system.initialized = size;
            allocate(system, root_data.get<uint32_t>(at + 20), false, size);
            if (type == 0x81 && id == active) bitmap = contents(system, 0, needed);
        }
        if (seen != (1u << copies) - 1) throw std::runtime_error("missing_exfat_bitmap");
        // Check root and all allocations made before the bitmap was available.
        for (size_t i = 0; i < claimed.size(); ++i)
            if (claimed[i]) require_allocated(i);
    }

    void scan(Node& dir, size_t depth, size_t prefix, unsigned copies = 0, unsigned active = 0) {
        if (depth >= 64 || dir.initialized > (64 << 20)) throw std::runtime_error("exfat_limit");
        auto raw = contents(dir, 0, dir.initialized);
        if (copies) reserve_system({raw}, copies, active);
        std::set<std::string> folded;
        for (size_t at = 0; at < raw.size();) {
            auto type = raw[at];
            if (!type) break;
            if (type != 0x85) {
                bool system = &dir == &root && (type == 0x81 || type == 0x82 || type == 0x83);
                if ((type & 0x80) && !system && !(type & 0x20))
                    throw std::runtime_error("unsupported_exfat_entry");
                at += 32;
                continue;
            }
            size_t len = (1 + raw[at+1]) * 32;
            if (len < 96 || len > raw.size() - at) throw std::runtime_error("exfat_directory");
            auto set = View{raw}.slice(at, len);
            at += len;
            uint16_t sum = 0;
            for (size_t j = 0; j < len; ++j)
                if (j != 2 && j != 3) sum = std::rotr(sum, 1) + set.data[j];
            if (sum != set.get<uint16_t>(2) || set.get<uint8_t>(32) != 0xc0)
                throw std::runtime_error("exfat_directory");
            auto name = filename(set);
            if (++entries > 65536 || prefix + name.size() > 4096) throw std::runtime_error("exfat_limit");
            if (!folded.insert(fold(name)).second) throw std::runtime_error("duplicate_name");
            auto& child = dir.children[name];
            bool directory = set.get<uint16_t>(4) & 0x10;
            auto size = set.get<uint64_t>(56);
            child.entry = {name, directory ? 0 : size, directory};
            child.initialized = set.get<uint64_t>(40);
            if (child.initialized > size) throw std::runtime_error("exfat_size");
            auto flags = set.get<uint8_t>(33);
            if (flags != 1 && flags != 3) throw std::runtime_error("unsupported_exfat_chain");
            allocate(child, set.get<uint32_t>(52), flags == 3, size);
        }
        Bytes{}.swap(raw);
        for (auto& [name, child] : dir.children)
            if (child.entry.directory) scan(child, depth + 1, prefix + name.size() + 1);
    }

    const Node* find(std::string_view path) const {
        validate(path);
        auto node = &root;
        while (!path.empty()) {
            if (!node->entry.directory) throw std::runtime_error("not_directory");
            auto slash = path.find('/');
            auto it = node->children.find(path.substr(0, slash));
            if (it == node->children.end()) return nullptr;
            node = &it->second;
            if (slash == path.npos) break;
            path.remove_prefix(slash + 1);
        }
        return node;
    }

public:
    explicit Exfat(Volume input) : volume(std::move(input)) {
        auto header = volume.read(0, 512);
        View boot{header};
        unsigned s = header[108], c = header[109];
        auto sectors = boot.get<uint64_t>(72);
        if (s < 9 || s > 12 || s + c > 25 || sectors < 24 || sectors > volume.length >> s)
            throw std::runtime_error("exfat_geometry");
        size_t sector = 1u << s;
        auto regions = volume.read(0, 24 * sector);
        verify_boot(View{regions}, sector);
        auto backup = View{regions}.slice(12 * sector, 12 * sector);
        verify_boot(backup, sector);
        if (boot.text(64, 42) != backup.text(64, 42) || boot.text(108, 3) != backup.text(108, 3))
            throw std::runtime_error("exfat_backup");
        uint64_t start = boot.get<uint32_t>(80), length = boot.get<uint32_t>(84);
        uint64_t first = boot.get<uint32_t>(88), clusters = boot.get<uint32_t>(92);
        unsigned copies = header[110], active = header[106] & 1;
        if ((copies != 1 && copies != 2) || active >= copies || start < 24 ||
            start + copies * length > first || length * sector < 4 * (clusters + 2))
            throw std::runtime_error("exfat_fat");
        if (!clusters || first > sectors || clusters != (sectors - first) >> c)
            throw std::runtime_error("exfat_heap");
        heap = first * sector;
        cluster = sector << c;
        fat = volume.read((start + active * length) * sector, 4 * (clusters + 2));
        claimed.resize(clusters);
        root.entry.directory = true;
        allocate(root, boot.get<uint32_t>(96), false, 0);
        scan(root, 0, 0, copies, active);
        bitmap.clear();
        fat.clear();
        claimed.clear();
    }

    std::optional<Entry> stat(std::string_view path) const override {
        if (auto item = find(path)) return item->entry;
        return {};
    }

    std::vector<Entry> list(std::string_view path) const override {
        auto dir = find(path);
        if (!dir) throw std::runtime_error("missing_path");
        if (!dir->entry.directory) throw std::runtime_error("not_directory");
        std::vector<Entry> result;
        for (auto& [_, child] : dir->children) result.push_back(child.entry);
        return result;
    }

    Bytes read(std::string_view path, uint64_t at, size_t count) const override {
        auto file = find(path);
        if (!file) throw std::runtime_error("missing_path");
        if (file->entry.directory) throw std::runtime_error("not_regular_file");
        bounds(file->entry.size, at, count);
        return contents(*file, at, count);
    }
};
}

std::shared_ptr<const Tree> exfat(Volume volume) {
    return std::make_shared<Exfat>(std::move(volume));
}
}
