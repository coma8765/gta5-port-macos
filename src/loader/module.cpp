#include "loader/module.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace ps5::loader {
namespace {
using Bytes = std::span<const uint8_t>;

Bytes range(Bytes bytes, uint64_t at, uint64_t size) {
    if (at > bytes.size() || size > bytes.size() - at)
        throw std::runtime_error("module_truncated");
    return bytes.subspan(at, size);
}

template<class T = uint64_t> T get(Bytes bytes, uint64_t at) {
    static_assert(std::endian::native == std::endian::little);
    T v;
    std::memcpy(&v, range(bytes, at, sizeof v).data(), sizeof v);
    return v;
}

struct Wrapper {
    Bytes elf;
    uint64_t base{};
    std::map<unsigned, Bytes> records;

    explicit Wrapper(Bytes file) : elf(file) {
        if (file.size() >= 8 && !std::memcmp(file.data(), "TESTWR01", 8)) {
            base = get(file, 8);
            if (base < 24 || base > file.size() || get(file, 16) != file.size() - base)
                throw std::runtime_error("invalid_test_wrapper");
            elf = file.subspan(base);
        } else if (get<uint32_t>(file, 0) == 0x1d3d154f) {
            auto count = get<uint16_t>(file, 24);
            auto header = get<uint16_t>(file, 12);
            if (!count || count > 256 || header < 32 + count * 32 ||
                get(file, 16) > file.size() || get(file, 16) < header)
                throw std::runtime_error("self_header");
            file = file.first(get(file, 16));
            base = 32 + count * 32;
            elf = range(file, base, header - base);
            for (unsigned i = 0; i < count; ++i) {
                auto record = range(file, 32 + i * 32, 32);
                auto flags = get(record, 0);
                range(file, get(record, 8), get(record, 16));
                if (!(flags & 0x800)) continue; // Non-segment records.
                if ((flags & 0xffff) != 0x2804 || get(record, 8) < header ||
                    get(record, 16) != get(record, 24))
                    throw std::runtime_error("opaque_segment");
                if (!records.emplace((flags >> 20) & 0xfff, record).second)
                    throw std::runtime_error("duplicate_record");
            }
            if (records.empty()) throw std::runtime_error("missing_records");
        }
    }

    uint64_t backing(unsigned index, uint64_t offset, uint64_t size) const {
        if (records.empty()) {
            range(elf, offset, size);
            return base + offset;
        }
        auto it = records.find(index);
        if (it == records.end() || get(it->second, 16) != size)
            throw std::runtime_error("missing_segment");
        return get(it->second, 8);
    }
};

uint64_t translate(const Module& m, uint64_t addr, uint64_t size) {
    for (auto seg : m.segments) {
        if (addr >= seg.vaddr && size <= seg.filesz && addr - seg.vaddr <= seg.filesz - size)
            return seg.offset + (addr - seg.vaddr);
    }
    throw std::runtime_error("unbacked_address");
}

void inventory(Module& m, Bytes file, Bytes dynamic) {
    if (dynamic.size() % 16 || dynamic.size() > 65536)
        throw std::runtime_error("invalid_dynamic");
    std::map<uint64_t, uint64_t> tags;
    std::vector<uint64_t> needed;
    for (size_t i = 0; ; i += 16) {
        if (i == dynamic.size()) throw std::runtime_error("unterminated_dynamic");
        auto tag = get(dynamic, i), value = get(dynamic, i + 8);
        if (!tag) break;
        if (tag == 1) needed.push_back(value);
        else tags[tag] = value;
    }
    auto table = [&](int address, int size) {
        if (!tags.contains(address) || !tags.contains(size))
            throw std::runtime_error("missing_dynamic_tag");
        return range(file, translate(m, tags[address], tags[size]), tags[size]);
    };
    if (!needed.empty()) {
        auto strings = table(5, 10);
        for (auto index : needed) {
            if (index >= strings.size()) throw std::runtime_error("string_bounds");
            auto name = strings.subspan(index, std::min<size_t>(256, strings.size() - index));
            auto end = std::find(name.begin(), name.end(), 0);
            if (end == name.end() || end == name.begin())
                throw std::runtime_error("invalid_dependency");
            std::string dep(name.begin(), end);
            if (dep == "." || dep == ".." ||
                dep.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_+.-") != dep.npos)
                throw std::runtime_error("unsafe_dependency");
            m.dependencies.push_back(dep);
        }
    }
    auto rela = [&](Bytes entries) {
        if (entries.size() % 24 || entries.size() > 24 * 65536)
            throw std::runtime_error("invalid_rela");
        for (size_t i = 0; i < entries.size(); i += 24) {
            auto target = get(entries, i);
            auto type = get<uint32_t>(entries, i+8);
            ++m.relocation_counts[type];
            if (type != 8) continue;
            if (get<uint32_t>(entries, i + 12) ||
                !std::any_of(m.segments.begin(), m.segments.end(), [&](Segment seg) {
                    return (seg.flags & 2) && seg.memsz >= 8 && target >= seg.vaddr &&
                           target - seg.vaddr <= seg.memsz - 8;
                }))
                throw std::runtime_error("invalid_relative");
            m.relative.push_back({target, get<int64_t>(entries, i+16)});
        }
    };
    if (tags.contains(7) || tags.contains(8)) {
        if (tags[9] != 24) throw std::runtime_error("invalid_rela_size");
        rela(table(7, 8));
    }
    if (tags.contains(23) || tags.contains(2)) {
        if (tags[20] != 7) throw std::runtime_error("unsupported_plt");
        rela(table(23, 2));
    }
    if (tags.contains(17) || tags.contains(36))
        throw std::runtime_error("unsupported_relocation_table");
}
}

Module inspect(Bytes file, bool main_program) {
    Wrapper wrapper(file);
    Bytes elf = wrapper.elf;
    auto type = get<uint16_t>(elf, 16);
    if (get<uint32_t>(elf, 0) != 0x464c457f || elf[4] != 2 || elf[5] != 1 ||
        elf[6] != 1 || get<uint16_t>(elf, 18) != 62 ||
        (type != 2 && type != 3 && type != 0xfe10))
        throw std::runtime_error("unsupported_elf");
    auto count = get<uint16_t>(elf, 56);
    if (!count || count > 256 || get<uint16_t>(elf, 54) != 56 ||
        get<uint16_t>(elf, 52) != 64)
        throw std::runtime_error("invalid_phdr");
    auto headers = range(elf, get(elf, 32), count * 56);
    Module m;
    m.entry = get(elf, 24);
    m.entry_size = file.size();
    m.elf_offset = wrapper.base;
    m.elf_type = type;
    m.program_headers = count;
    m.wrapper_records = wrapper.records.empty() ? 0 : get<uint16_t>(file, 24);
    m.module_kind = m.wrapper_records ? "self" : wrapper.base ? "test_wrapper" : "elf";
    std::optional<Segment> dynamic;
    bool executable = false;
    for (unsigned i = 0; i < count; ++i) {
        auto ph = headers.subspan(i * 56, 56);
        auto kind = get<uint32_t>(ph, 0);
        Segment seg{get(ph, 8), get(ph, 16), get(ph, 32), get(ph, 40), get<uint32_t>(ph, 4)};
        if (kind != 1 && kind != 2 && kind != 7) continue;
        auto align = get(ph, 48);
        if (seg.memsz < seg.filesz || seg.memsz > (1ull << 30) ||
            seg.vaddr > (1ull << 47) - seg.memsz ||
            (align && (!std::has_single_bit(align) || seg.offset % align != seg.vaddr % align)))
            throw std::runtime_error("invalid_segment");
        if (kind == 2) {
            if (dynamic) throw std::runtime_error("duplicate_dynamic");
            dynamic = seg;
        } else if (kind == 7) {
            if (m.tls) throw std::runtime_error("duplicate_tls");
            if (seg.memsz) m.tls = seg;
        } else {
            seg.offset = wrapper.backing(i, seg.offset, seg.filesz);
            for (auto other : m.segments)
                if (other.vaddr < seg.vaddr + seg.memsz && seg.vaddr < other.vaddr + other.memsz)
                    throw std::runtime_error("overlapping_loads");
            if ((seg.flags & 1) && m.entry >= seg.vaddr && m.entry - seg.vaddr < seg.filesz)
                executable = true;
            m.segments.push_back(seg);
        }
    }
    if (m.segments.empty() || (main_program && !executable))
        throw std::runtime_error("invalid_entry");
    if (m.tls && m.tls->filesz)
        m.tls->offset = translate(m, m.tls->vaddr, m.tls->filesz);
    if (dynamic)
        inventory(m, file, range(file, translate(m, dynamic->vaddr, dynamic->filesz), dynamic->filesz));
    return m;
}
}
