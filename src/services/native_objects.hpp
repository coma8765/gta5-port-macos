#pragma once
#include "loader/native_image.hpp"

#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <set>
#include <string_view>

namespace ps5::services {
// Initial data only. No library code, host streams, or implicit DT_INIT.
// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libc/
// src/RuntimeSupport.cpp:113-115 and include/FileStream.hpp:104-128 describe
// standard streams. src/LocaleSupport.cpp:1831-1869,1932-1936 describes the
// facet slots, ids and locale globals. The supplying ELF
// determines the actual backing and every pointer is rebuilt in guest space.
// NID names: claimore22/ps5rs 6122a08e05bebf74f997358fa6ed3138e11fedeb,
// data/stubs/by_library/libc.txt.
class NativeObjects {
public:
    static constexpr uint64_t extent = 0x4000;
    struct Stop {
        std::string_view nid; // first referring vtable for shared code
        unsigned slot;        // zero-based virtual function index
        loader::SymbolKind kind = loader::SymbolKind::function;
    };

    NativeObjects(std::span<const uint8_t> file, uint64_t base);
    const std::vector<loader::NativeExport>& exports() const { return objects; }
    const std::vector<uint64_t>& addresses() const { return verified; }
    const std::map<uint64_t, Stop>& traps() const { return stops; }

    // The complete (D1) bad_cast destructor delegates to std::exception
    // with no owned members, vptr rewrite or deallocation. Only the verified
    // address point supports that contract. D0 and other virtuals stay traps.
    bool supports_bad_cast_d1() const { return bad_cast_vptr != 0; }
    void destroy_bad_cast(cpu::GuestMemory& memory, uint64_t self) const {
        std::array<uint8_t, 8> value{};
        if (!bad_cast_vptr || !self || self % 8 || self >= (1ull << 47) ||
            memory.read(self, value) != cpu::CopyResult::ok ||
            std::bit_cast<uint64_t>(value) != bad_cast_vptr)
            throw std::runtime_error("invalid_bad_cast_destructor");
    }

    bool contains(uint64_t address, int64_t addend) const {
        const auto it = sizes.find(address);
        return it != sizes.end() && addend >= 0 && uint64_t(addend) < it->second;
    }

    // Use a fresh engine and a reserved, disjoint extent. Discard on map failure.
    void map(cpu::Engine& engine) const {
        engine.map(base_, page, 6);
        engine.map(base_ + page, 2 * page, 4);
        engine.map(base_ + 3 * page, page, 5);
        engine.write(base_, std::span(bytes).first(page));
        engine.write(base_ + page, std::span(bytes).subspan(page, 2 * page));
        engine.write(base_ + 3 * page, std::span(bytes).last(page));
    }

private:
    static constexpr uint64_t page = 4096;
    uint64_t base_, bad_cast_vptr{};
    std::array<uint8_t, extent> bytes{};
    std::vector<loader::NativeExport> objects;
    std::vector<uint64_t> verified;
    std::map<uint64_t, Stop> stops;
    std::map<uint64_t, unsigned> sizes;
};

inline NativeObjects::NativeObjects(std::span<const uint8_t> file, uint64_t base) : base_(base) {
    static_assert(std::endian::native == std::endian::little);
    auto check = [](bool valid, const char* error) {
        if (!valid) throw std::runtime_error(error);
    };
    check(base && !(base % page) && base <= (1ull << 47) - extent, "invalid_native_object_base");
    check(file.size() <= 16u << 20, "native_object_file_limit");
    const auto m = loader::inspect(file, false);
    check(m.soname == "libc.prx" && m.elf_type == 0xfe18 && loader::native_image(m) &&
          m.abi == 0x209 && m.symbol_error.empty() && !m.versioned && !m.compact_relative,
          "unsupported_native_object_module");

    auto segment = [&](uint64_t addr, size_t size, unsigned flags, bool bss = false) -> size_t {
        for (const auto& s : m.segments) {
            if (s.flags != flags || addr < s.vaddr) continue;
            const auto offset = addr - s.vaddr;
            const auto end = bss ? s.memsz : s.filesz;
            if (offset <= end && size <= end - offset && (!bss || offset >= s.filesz))
                return s.offset + offset;
        }
        throw std::runtime_error("invalid_native_object_segment");
    };
    // Resolve the defining ELF's local library/module indices (D/A) only
    // after checking its export tags. The importing image has its own IDs.
    auto get = [&]<class T = uint64_t>(size_t offset, T value = {}) {
        check(offset <= file.size() && sizeof(T) <= file.size() - offset, "invalid_native_object_tag");
        std::memcpy(&value, file.data() + offset, sizeof(T));
        return value;
    };
    uint64_t strings{}, length{};
    std::optional<uint64_t> module, library;
    std::set<uint64_t> unique;
    for (size_t i = 0; i < m.program_headers; ++i) {
        auto ph = m.elf_offset + get(m.elf_offset + 32) + i * 56;
        if (get(ph, uint32_t{}) != 2) continue;
        const auto size = get(ph + 32);
        const auto start = loader::native_backing(m, file, get(ph + 16), size, get(ph + 8), "invalid_native_object_tag");
        for (auto at = start; at < start + size; at += 16) {
            const auto tag = get(at), value = get(at + 8);
            if (!tag) break;
            switch (tag) {
            case 2: case 4: case 5: case 6: case 7: case 8: case 9:
            case 10: case 11: case 14: case 20: case 23: case 0x6ffffef5:
                check(unique.insert(tag).second, "duplicate_native_object_tag");
            }
            if (tag == 5) strings = value;
            if (tag == 10) length = value;
            if (tag == 0x61000043) {
                check(!module && value >> 32 == 257, "invalid_native_object_module");
                module = uint32_t(value);
            }
            if (tag == 0x61000047 && value >> 48 == 3) {
                check(!library && value >> 32 == 0x30001, "invalid_native_object_library");
                library = uint32_t(value);
            }
        }
    }
    for (const auto name : {module, library}) {
        check(name && *name <= length && length - *name >= 5, "missing_native_object_tags");
        const auto at = segment(strings, length, 0) + *name;
        check(std::memcmp(file.data() + at, "libc", 5) == 0, "invalid_native_object_name");
    }

    std::map<uint64_t, const loader::Relocation*> writes;
    for (const auto& r : m.relocations)
        check(writes.emplace(r.vaddr, &r).second, "duplicate_native_object_write");
    auto pointer = [&](uint64_t addr) {
        auto it = writes.find(addr);
        check(it != writes.end(), "missing_native_object_pointer");
        const auto& r = *it->second;
        check(!r.plt && r.type == 8 && !r.symbol && r.addend >= 0, "invalid_native_object_pointer");
        return uint64_t(r.addend);
    };
    // Only the slots explicitly described by the ABI may be relocated.
    std::map<uint64_t, uint64_t> claimed;
    auto claim = [&](uint64_t addr, size_t size, size_t first = 0, size_t count = 0) {
        const auto end = addr + size;
        auto next = claimed.lower_bound(addr);
        check((next == claimed.end() || next->first >= end) &&
              (next == claimed.begin() || std::prev(next)->second <= addr), "native_object_alias");
        claimed.emplace(addr, end);
        for (auto i = writes.lower_bound(addr < 7 ? 0 : addr - 7); i != writes.end() && i->first < end; ++i)
            check(i->first >= addr + first && i->first < addr + first + count * 8 &&
                  (i->first - addr - first) % 8 == 0, "unexpected_native_object_write");
    };
    size_t rw = 0, ro = page;
    auto allocate = [&](size_t size, bool writable) {
        auto& cursor = writable ? rw : ro;
        const auto offset = (cursor + 15) & ~size_t{15};
        cursor = offset + size;
        check(cursor <= (writable ? page : 3 * page), "native_object_capacity");
        return offset;
    };
    auto put = [&](size_t offset, uint64_t guest) {
        std::memcpy(bytes.data() + offset, &guest, 8);
    };

    enum Kind { stream, zero, constant, table };
    struct Spec { const char* nid; unsigned size; Kind kind; };
    static constexpr Spec specs[] = {
        {"P330P3dFF68", 4, constant}, {"FQ9NFbBHb5Y", 8, constant}, // _BADOFF
        {"1TDo-ImqkJc", 456, stream}, {"2sWzhYqFH4E", 456, stream}, {"H8AprKeZtNg", 456, stream},
        {"5PfqUBaQf4g", 96, zero}, {"wiR+rIcbnlc", 24, zero}, // cout, _Fpz
        {"Qoo175Ig+-k", 8, zero}, {"H4fcpQOpc08", 4, zero}, // classic locale, id counter
        {"Cv+zC4EjGMA", 8, zero}, {"eVFYZnYNDo0", 8, zero}, {"E14mW8pVpoE", 8, zero}, // facet IDs
        {"byV+FWlAnB4", 80, table}, {"pZ9WXcClPO8", 80, table}, {"9ByRMdo7ywg", 80, table},
        {"apHKv46QaCw", 48, table}, {"-L+-8F0+gBc", 48, table}, {"yLE5H3058Ao", 48, table},
        {"aK1Ymf-NhAs", 104, table}, {"1kZFcktOm+s", 112, table}
    };
    std::map<std::string_view, uint64_t> source;
    std::map<uint64_t, size_t> mapped;
    auto definition = [&](const char* nid, unsigned size, bool optional) -> std::optional<uint64_t> {
        const auto name = std::string(nid) + "#D#A";
        auto it = std::ranges::find(m.symbols, name, &loader::Symbol::name);
        if (optional && it == m.symbols.end()) return {};
        check(it != m.symbols.end() && it->section && it->section < 0xff00 &&
              (it->info == 0x11 || it->info == 0x21) && it->visibility == 3 && it->size == size &&
              !(it->value % std::min(8u, size)) &&
              std::find_if(it + 1, m.symbols.end(), [&](auto& s) { return s.name == name; }) == m.symbols.end(),
              "invalid_native_object_export");
        return it->value;
    };
    auto publish = [&](const char* nid, unsigned size, uint64_t guest) {
        check(sizes.emplace(guest, size).second, "native_object_alias");
        objects.push_back({nid, loader::SymbolKind::data, guest});
        verified.push_back(guest);
    };
    auto install = [&](Spec spec, bool optional = false) {
        auto [nid, size, kind] = spec;
        const auto address = definition(nid, size, optional);
        if (!address) return false;
        const auto addr = *address;
        const auto file_offset = segment(addr, size, kind == constant ? 4 : 6, kind == zero);
        claim(addr, size, 8, kind == table ? size / 8 - 1 : kind == stream ? 7 : 0);
        const auto dest = allocate(size, kind == zero || kind == stream);
        if (kind == constant || kind == stream)
            std::memcpy(bytes.data() + dest, file.data() + file_offset, size);
        if (kind == table) check(!get(file_offset), "unsupported_native_vtable_offset");
        source.emplace(nid, addr);
        mapped.emplace(addr, dest);
        publish(nid, size, base + dest);
        return true;
    };
    for (auto spec : specs) install(spec);

    // Only class and single-inheritance type descriptors are supported.
    // Their address points follow offset-to-top and typeinfo (two words).
    const auto plain = source.at("byV+FWlAnB4"), single = source.at("pZ9WXcClPO8");
    std::map<uint64_t, uint64_t> types;
    auto typeinfo = [&](auto&& self, uint64_t addr, unsigned depth) -> uint64_t {
        if (types.contains(addr)) return types.at(addr);
        check(depth < 16 && !(addr % 8), "invalid_native_rtti");
        const auto vptr = pointer(addr);
        check(vptr == plain + 16 || vptr == single + 16, "unsupported_native_rtti");
        const size_t size = vptr == plain + 16 ? 16 : 24;
        segment(addr, size, 6);
        claim(addr, size, 0, size / 8);
        const auto dest = allocate(size, false);
        put(dest, base + mapped.at(vptr - 16) + 16);
        const auto name = pointer(addr + 8);
        size_t len = 0;
        do {
            check(len < 256, "invalid_native_rtti_name");
            ++len;
        } while (file[segment(name + len - 1, 1, 4)]);
        check(len > 1, "invalid_native_rtti_name");
        const auto text = allocate(len, false);
        claim(name, len);
        std::memcpy(bytes.data() + text, file.data() + segment(name, len, 4), len);
        put(dest + 8, base + text);
        if (size == 24) put(dest + 16, self(self, pointer(addr + 16), depth + 1));
        types.emplace(addr, base + dest);
        return base + dest;
    };
    // Every code address leads to a terminal INT3. Preserve callback aliases
    // without exposing source code, native pointers or a successful RET.
    std::fill(bytes.begin() + 3 * page, bytes.end(), 0xcc);
    std::map<uint64_t, uint64_t> callbacks;
    // The three consecutive BSS buffers retain the end/start aliases.
    // The two remaining stream pointers are interior to the same FILE.
    const auto buffers = allocate(3 * 256, true);
    const auto first = pointer(source.at("1TDo-ImqkJc") + 8);
    segment(first, 3 * 256, 6, true);
    claim(first, 3 * 256);
    unsigned stream_index = 0;
    auto relocate = [&](Spec spec) {
        auto [nid, size, kind] = spec;
        const auto addr = source.at(nid);
        const auto dest = mapped.at(addr);
        if (kind == stream) {
            const auto offset = stream_index++ * 256;
            for (unsigned i = 1; i <= 5; ++i) {
                const auto p = offset + (i == 2 ? 256 : 0);
                check(pointer(addr + i * 8) == first + p, "invalid_native_stream_buffer");
                put(dest + i * 8, base + buffers + p);
            }
            for (unsigned i : {48, 56}) {
                const auto delta = i == 48 ? 126 : 68;
                check(pointer(addr + i) == addr + delta, "invalid_native_stream_pointer");
                put(dest + i, base + dest + delta);
            }
        } else if (kind == table) {
            put(dest + 8, typeinfo(typeinfo, pointer(addr + 8), 0));
            for (unsigned i = 16; i < size; i += 8) {
                const auto code = pointer(addr + i);
                segment(code, 1, 1);
                const auto [it, added] = callbacks.emplace(code, base + 3 * page + callbacks.size());
                if (added) stops.emplace(it->second, Stop{nid, (i - 16) / 8});
                put(dest + i, it->second);
            }
        }
    };
    for (auto spec : specs) relocate(spec);

    // Append optional definitions after all required backing so existing
    // guest addresses stay stable. Malformed definitions still fail.
    install({"VmqsS6auJzo", 8, zero}, true);
    install({"HIhqigNaOns", 16, constant}, true); // _Inf
    static constexpr Spec tables[] = {
        {"aeHxLWwq0gQ", 56, table}, {"CSEjkTYt5dw", 56, table}, // pointer, function type_info
        {"Bq8m04PN1zw", 48, table}, {"tVHE+C8vGXk", 48, table}  // system_error, bad_cast
    };
    for (auto spec : tables)
        if (install(spec, true)) relocate(spec);

    // ios_base::failure, runtime_error, bad_cast and ios_base all use
    // __si_class_type_info. A table may already have visited the same object.
    for (auto nid : {"sBCTjFk7Gi4", "bLPn1gfqSW8", "qOD-ksTkE08", "BJCgW9-OxLA"}) {
        if (auto addr = definition(nid, 24, true)) {
            check(pointer(*addr) == single + 16, "invalid_native_rtti");
            publish(nid, 24, typeinfo(typeinfo, *addr, 0));
            if (std::string_view(nid) != "qOD-ksTkE08" || !source.contains("tVHE+C8vGXk")) continue;
            // Require the exported complete destructor in the first callable
            // slot and the exact single-inheritance RTTI chain.
            const auto table = source.at("tVHE+C8vGXk");
            const auto parent = pointer(*addr + 16);
            auto named = [&](uint64_t info, const auto& name) {
                auto at = segment(pointer(info + 8), sizeof(name), 4);
                return !std::memcmp(file.data() + at, name, sizeof(name));
            };
            constexpr auto d1 = "47RvLSo2HN8#D#A";
            const auto it = std::ranges::find(m.symbols, d1, &loader::Symbol::name);
            if (it != m.symbols.end() && std::ranges::count(m.symbols, d1, &loader::Symbol::name) == 1 &&
                (it->info == 0x12 || it->info == 0x22) && it->section && it->section < 0xff00 &&
                it->visibility == 3 && it->size && it->value == pointer(table + 16) &&
                pointer(table + 8) == *addr && pointer(parent) == plain + 16 &&
                named(*addr, "St8bad_cast") && named(parent, "St9exception"))
                bad_cast_vptr = base + mapped.at(table) + 16;
        }
    }
}
}
