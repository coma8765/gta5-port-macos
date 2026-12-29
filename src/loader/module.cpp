#include "loader/module.hpp"
#include "loader/relocation_inventory.hpp"

#include <algorithm>
#include <bit>
#include <bitset>
#include <memory>
#include <set>
#include <string_view>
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
        } else if (get<uint32_t>(file, 0) != 0x464c457f) {
            throw std::runtime_error("unsupported_wrapper");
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

std::string string_at(Bytes strings, uint64_t index) {
    if (index >= strings.size()) throw std::runtime_error("string_bounds");
    auto name = strings.subspan(index, std::min<size_t>(256, strings.size() - index));
    auto end = std::find(name.begin(), name.end(), 0);
    if (end == name.end() || std::any_of(name.begin(), end, [](uint8_t c) {
            return c < 0x20 || c > 0x7e;
        }))
        throw std::runtime_error("invalid_dynamic_string");
    return std::string(name.begin(), end);
}

// No section headers required. A SysV hash has one chain per dynamic symbol.
// For GNU hash, follow the final bucket to its end marker.
constexpr size_t symbol_limit = 65536;
size_t symbol_count(const Module& m, Bytes file, const std::map<uint64_t, uint64_t>& tags) {
    constexpr size_t limit = symbol_limit;
    auto view = [&](uint64_t addr, uint64_t size) {
        return range(file, translate(m, addr, size), size);
    };
    if (tags.contains(4)) {
        auto addr = tags.at(4);
        auto header = view(addr, 8);
        auto buckets = get<uint32_t>(header, 0), count = get<uint32_t>(header, 4);
        if (!buckets || buckets > limit || !count || count > limit)
            throw std::runtime_error("invalid_hash");
        view(addr, 8 + 4 * (buckets + count));
        return count;
    }
    if (!tags.contains(0x6ffffef5)) throw std::runtime_error("missing_symbol_count");
    auto addr = tags.at(0x6ffffef5);
    auto header = view(addr, 16);
    auto buckets = get<uint32_t>(header, 0), first = get<uint32_t>(header, 4);
    auto bloom = get<uint32_t>(header, 8);
    if (!buckets || buckets > limit || !first || first > limit || !bloom || bloom > limit)
        throw std::runtime_error("invalid_gnu_hash");
    addr += 16 + 8 * bloom;
    auto table = view(addr, buckets * 4);
    uint32_t last = 0;
    for (size_t i = 0; i < table.size(); i += 4)
        last = std::max(last, get<uint32_t>(table, i));
    if (!last) return first;
    for (size_t i = last; i >= first && i < limit; ++i)
        if (get<uint32_t>(view(addr + 4 * (buckets + i - first), 4), 0) & 1) return i + 1;
    throw std::runtime_error("invalid_gnu_hash");
}

bool valid_name(std::string_view name) {
    return !name.empty() && name != "." && name != ".." && name.find_first_not_of(
        "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_+.-") == name.npos;
}

std::optional<NativeExports> native_exports(Bytes dynamic, Bytes strings) {
    NativeExports out;
    std::set<std::string> names;
    for (size_t i = 0; i < dynamic.size(); i += 16) {
        const auto tag = get(dynamic, i);
        if (!tag) break;
        // Reject mixed legacy and current module/export descriptors.
        if (tag == 0x6100000d || tag == 0x61000013) return {};
        if (tag != 0x61000043 && tag != 0x61000047) continue;
        const auto value = get(dynamic, i + 8);
        const auto id = value >> 48;
        NativeExports::Tag entry{string_at(strings, uint32_t(value)), uint16_t(value >> 32)};
        if (!valid_name(entry.name)) return {};
        if (tag == 0x61000043) {
            if (id || !out.module.name.empty()) return {};
            out.module = entry;
        } else if (id >= native_alphabet.size() || !names.insert(entry.name).second ||
                   !out.libraries.emplace(id, entry).second) return {};
    }
    if (out.module.name.empty() || out.libraries.empty()) return {};
    return out;
}

struct References {
    std::bitset<symbol_limit> used, called, eager;
    bool invalid{};
};

NativeImports native_imports(const Module& m, Bytes dynamic, Bytes strings, const References& refs) {
    NativeImports out;
    if ((m.elf_type != 0xfe10 && m.elf_type != 0xfe18) || refs.invalid || !m.symbol_error.empty() || m.versioned) return {};
    out.abi = m.abi;
    std::set<std::string> dependencies;
    // Only a module must immediately follow DT_NEEDED. Library IDs are global to this image.
    bool pending = false;
    size_t next = 0;
    for (size_t i = 0; i < dynamic.size(); i += 16) {
        const auto tag = get(dynamic, i);
        if (pending != (tag == 0x61000045)) return {};
        if (!tag) break;
        pending = tag == 1;
        if (tag != 0x61000045 && tag != 0x61000049) continue;
        const auto value = get(dynamic, i + 8);
        const auto id = value >> 48;
        if (id >= native_alphabet.size()) return {};
        NativeImports::Tag entry{string_at(strings, uint32_t(value)), {}, uint16_t(value >> 32)};
        if (!valid_name(entry.name)) return {};
        if (tag == 0x61000045) {
            entry.dependency = m.dependencies.at(next++);
            if (!dependencies.insert(entry.dependency).second || !out.modules.emplace(id, entry).second) return {};
        } else if (!out.libraries.emplace(id, entry).second) return {};
    }
    if (out.modules.empty() || out.libraries.empty()) {
        // A self-contained shared library need not import anything.
        if (m.elf_type != 0xfe18 || m.import_tag_count || !m.dependencies.empty()) return {};
    }
    for (size_t i = 1; i < refs.used.size(); ++i) {
        if (!refs.used[i]) continue;
        if (i >= m.symbols.size()) return {};
        const auto& sym = m.symbols[i];
        if (sym.section) continue;
        const auto& name = sym.name;
        if (name.size() != 15 || name[11] != '#' || name[13] != '#' ||
            name.find_first_not_of(native_alphabet) != 11 || (sym.visibility & 3) ||
            ((sym.info >> 4) != 1 && (sym.info >> 4) != 2)) return {};
        auto lib = native_alphabet.find(name[12]), mod = native_alphabet.find(name[14]);
        if (lib == native_alphabet.npos || mod == native_alphabet.npos ||
            !out.libraries.contains(lib) || !out.modules.contains(mod)) return {};
        uint8_t type = sym.info & 15;
        if (type > 2) return {};
        // JUMP_SLOT supplies function evidence for STT_NOTYPE, but an
        // explicit STT_OBJECT in a call slot cannot match either kind.
        if (refs.called[i]) type = type == 1 ? 0 : 2;
        out.symbols.push_back({name.substr(0, 11), uint8_t(lib), uint8_t(mod), type,
                               refs.eager[i], uint32_t(i)});
    }
    out.valid = true;
    return out;
}

void inventory(Module& m, Bytes file, Bytes dynamic, RelocationInventory* counts, NativeImports* imports,
               bool plugin) {
    if (dynamic.size() % 16 || dynamic.size() > 65536)
        throw std::runtime_error("invalid_dynamic");
    std::map<uint64_t, uint64_t> tags;
    std::vector<size_t> needed;
    constexpr size_t table_limit = 65536;
    bool duplicate_relocation_tag = false;
    std::unique_ptr<References> refs;
    if (imports) refs = std::make_unique<References>();
    for (size_t i = 0; ; i += 16) {
        if (i == dynamic.size()) throw std::runtime_error("unterminated_dynamic");
        auto tag = get(dynamic, i), value = get(dynamic, i + 8);
        if (!tag) break;
        // As in AnyPS5 7251c7a8 GuestImageReader, never mix legacy and
        // current needed-module IDs when authorizing native imports.
        if (imports && !counts && tag == 0x6100000f) refs->invalid = true;
        if (tag == 0x61000045 || tag == 0x61000049) ++m.import_tag_count;
        if (tag == 1) needed.push_back(i);
        else {
            if ((tag == 12 || tag == 25 || tag == 27 || tag == 32 || tag == 33) && tags.contains(tag))
                throw std::runtime_error("duplicate_initializer_tag");
            if (plugin && (tag == 13 || tag == 26 || tag == 28) && tags.contains(tag))
                throw std::runtime_error("duplicate_finalizer_tag");
            if (tags.contains(tag) &&
                (tag == 2 || tag == 7 || tag == 8 || tag == 9 || tag == 20 || tag == 23))
                duplicate_relocation_tag = true;
            if (!counts && tag == 8 && value > 24 * table_limit) m.compact_relative = true;
            if ((counts || imports || m.compact_relative) && duplicate_relocation_tag)
                throw std::runtime_error("duplicate_relocation_tag");
            if (imports && !counts && tags.contains(tag) &&
                (tag == 24 || tag == 30 || tag == 0x6ffffffb))
                refs->invalid = true;
            if (tags.contains(tag) &&
                (tag == 4 || tag == 5 || tag == 6 || tag == 10 || tag == 11 || tag == 0x6ffffef5)) {
                m.ambiguous_symbols = true;
                if (refs) refs->invalid = true;
            }
            tags[tag] = value;
        }
    }
    auto table = [&](int address, int size) {
        if (!tags.contains(address) || !tags.contains(size))
            throw std::runtime_error("missing_dynamic_tag");
        return range(file, translate(m, tags[address], tags[size]), tags[size]);
    };
    // DT_INIT, DT_INIT_ARRAY and DT_PREINIT_ARRAY (including size tags).
    m.has_initializers = tags.contains(12) || tags.contains(25) || tags.contains(27) ||
                         tags.contains(32) || tags.contains(33);
    // DT_INIT/DT_FINI are code addresses. The corresponding arrays contain
    // pointers whose final targets must be checked after relocation.
    auto lifecycle = [&](bool fini) {
        const auto direct = fini ? 13 : 12, array = fini ? 26 : 25, size = fini ? 28 : 27;
        if (tags.contains(direct)) {
            const auto target = tags.at(direct);
            if (std::ranges::none_of(m.segments, [&](const Segment& s) {
                    return (s.flags & 1) && target >= s.vaddr && target - s.vaddr < s.filesz;
                }))
                throw std::runtime_error(fini ? "invalid_finalizer" : "invalid_initializer");
            (fini ? m.fini : m.init) = target;
        }
        if (tags.contains(array) != tags.contains(size))
            throw std::runtime_error(fini ? "missing_finalizer_tag" : "missing_initializer_tag");
        if (!tags.contains(size) || !tags.at(size)) return;
        const auto address = tags.at(array), bytes = tags.at(size);
        if (bytes % 8 || bytes > 65536 || std::ranges::none_of(m.segments, [&](const Segment& s) {
                return (s.flags & 4) && address >= s.vaddr && bytes <= s.memsz &&
                       address - s.vaddr <= s.memsz - bytes;
            }))
            throw std::runtime_error(fini ? "invalid_finalizer_array" : "invalid_initializer_array");
        (fini ? m.fini_array : m.init_array) = address;
        (fini ? m.fini_array_size : m.init_array_size) = bytes;
    };
    lifecycle(false);
    if (plugin) lifecycle(true);
    m.unsupported_preinit = tags.contains(32) != tags.contains(33) || (tags.contains(33) && tags.at(33));
    m.bind_now = tags.contains(24) || (tags[30] & 8) || (tags[0x6ffffffb] & 1);
    m.versioned = tags.contains(0x6ffffff0) || tags.contains(0x6ffffffc) || tags.contains(0x6ffffffe);
    Bytes strings;
    const bool exports = m.elf_type == 0xfe18 && tags.contains(0x61000043) && tags.contains(0x61000047);
    if (!needed.empty() || tags.contains(14) || tags.contains(6))
        strings = table(5, 10);
    if (exports && !m.ambiguous_symbols) {
        try {
            m.native_exports = native_exports(dynamic, strings.empty() ? table(5, 10) : strings);
        } catch (const std::runtime_error&) {
            // Invalid optional tag offsets must not discard the candidate inventory.
        }
    }
    if (tags.contains(14)) m.soname = string_at(strings, tags[14]);
    for (auto offset : needed) {
        auto dep = string_at(strings, get(dynamic, offset + 8));
        if (!valid_name(dep)) throw std::runtime_error("unsafe_dependency");
        m.dependencies.push_back(dep);
        // Preserve the supported single-letter DT_NEEDED / module / library
        // triples. Adjacency alone never establishes a provider.
        if (m.elf_type == 0xfe10 && dynamic.size() - offset >= 48 &&
            get(dynamic, offset + 16) == 0x61000045 && get(dynamic, offset + 32) == 0x61000049) {
            auto mod = get(dynamic, offset + 24), lib = get(dynamic, offset + 40);
            if ((mod >> 48) < 26 && (lib >> 48) < 26) {
                std::string suffix{'#', char('A' + (lib >> 48)), '#', char('A' + (mod >> 48))};
                m.import_hints.emplace(dep, ImportHint{suffix, uint16_t(mod >> 32), uint16_t(lib >> 32),
                                                       string_at(strings, uint32_t(mod)),
                                                       string_at(strings, uint32_t(lib))});
            }
        }
    }
    size_t remaining = relocation_scan_limit; // Both tables together.
    Bytes ordinary;
    auto rela = [&](Bytes entries, bool plt) {
        if (entries.size() % 24 || (!counts && plt && entries.size() / 24 > table_limit))
            throw std::runtime_error("invalid_rela");
        if (counts || imports || m.compact_relative) {
            if (entries.size() / 24 > remaining) throw std::runtime_error("relocation_scan_limit");
            remaining -= entries.size() / 24;
            if (!plt) ordinary = entries;
            else if (!ordinary.empty() && !entries.empty() &&
                     ordinary.data() < entries.data() + entries.size() &&
                     entries.data() < ordinary.data() + ordinary.size())
                throw std::runtime_error("overlapping_relocation_tables");
        }
        for (size_t i = 0; i < entries.size(); i += 24) {
            auto target = get(entries, i);
            auto type = get<uint32_t>(entries, i+8);
            if (refs) {
                const auto index = get<uint32_t>(entries, i + 12);
                if (index >= refs->used.size() || (!index && (type == 6 || type == 7)))
                    refs->invalid = true;
                else if (index) {
                    refs->used.set(index);
                    if (type == 7) refs->called.set(index);
                    // A single non-lazy use requires this symbol at startup.
                    if (!plt || type != 7 || m.bind_now) refs->eager.set(index);
                }
            }
            if (counts) {
                auto& types = plt ? counts->plt : counts->rela;
                ++types[type];
                if (types.size() > 256) throw std::runtime_error("relocation_type_limit");
            } else {
                ++m.relocation_counts[type];
                if (m.compact_relative && type == 8) {
                    if (plt) throw std::runtime_error("unsupported_plt_relative");
                } else {
                    if (!plt && m.relocations.size() >= table_limit)
                        throw std::runtime_error("invalid_rela");
                    m.relocations.push_back({target, get<int64_t>(entries, i+16), type,
                                             get<uint32_t>(entries, i+12), plt});
                }
            }
            if (type != 8) continue;
            if (get<uint32_t>(entries, i + 12) ||
                !std::any_of(m.segments.begin(), m.segments.end(), [&](Segment seg) {
                    return (seg.flags & 2) && seg.memsz >= 8 && target >= seg.vaddr &&
                           target - seg.vaddr <= seg.memsz - 8;
                }))
                throw std::runtime_error("invalid_relative");
            if (!counts) m.relative.push_back({target, get<int64_t>(entries, i+16)});
        }
    };
    if (tags.contains(7) || tags.contains(8)) {
        if (tags[9] != 24) throw std::runtime_error("invalid_rela_size");
        rela(table(7, 8), false);
    }
    if (tags.contains(23) || tags.contains(2)) {
        if (tags[20] != 7) throw std::runtime_error("unsupported_plt");
        rela(table(23, 2), true);
    }
    if (tags.contains(17) || tags.contains(36))
        throw std::runtime_error("unsupported_relocation_table");

    if (counts && !imports) return;
    if (m.compact_relative) {
        std::ranges::sort(m.relative, {}, &Relative::vaddr);
        for (size_t i = 1; i < m.relative.size(); ++i)
            if (m.relative[i].vaddr - m.relative[i - 1].vaddr < 8)
                throw std::runtime_error("overlapping_relocations");
    }

    // Retain the relocation inventory even if symbols cannot be interpreted.
    // The mapping planner treats symbol_error as a startup blocker.
    if (tags.contains(6)) {
        try {
            if (tags[11] != 24) throw std::runtime_error("invalid_syment");
            auto count = symbol_count(m, file, tags);
            auto symbols = range(file, translate(m, tags[6], count * 24), count * 24);
            for (size_t i = 0; i < symbols.size(); i += 24) {
                auto name = string_at(strings, get<uint32_t>(symbols, i));
                m.symbols.push_back({name, get(symbols, i+8), get(symbols, i+16),
                                     get<uint16_t>(symbols, i+6), symbols[i+4], symbols[i+5]});
            }
        } catch (const std::runtime_error& error) {
            m.symbols.clear();
            m.symbol_error = error.what();
        }
    }
    if (imports) {
        try {
            *imports = native_imports(m, dynamic, strings, *refs);
        } catch (const std::runtime_error&) {
            // Bad diagnostic tag strings must not invalidate the relocation counts.
            *imports = {};
        }
    }
}

Module parse(Bytes file, bool main_program, RelocationInventory* counts, NativeImports* imports = nullptr,
             bool plugin = false) {
    Wrapper wrapper(file);
    Bytes elf = wrapper.elf;
    auto type = get<uint16_t>(elf, 16);
    // A native shared library can never be the main program.
    bool native_library = !main_program && type == 0xfe18;
    if (get<uint32_t>(elf, 0) != 0x464c457f || elf[4] != 2 || elf[5] != 1 ||
        elf[6] != 1 || get<uint16_t>(elf, 18) != 62 ||
        (type != 2 && type != 3 && type != 0xfe10 && !native_library))
        throw std::runtime_error("unsupported_elf");
    auto count = get<uint16_t>(elf, 56);
    if (!count || count > 256 || get<uint16_t>(elf, 54) != 56 ||
        get<uint16_t>(elf, 52) != 64)
        throw std::runtime_error("invalid_phdr");
    auto headers = range(elf, get(elf, 32), count * 56);
    Module m;
    m.abi = get<uint16_t>(elf, 7);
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
        if (kind == 0x6474e550) { // PT_GNU_EH_FRAME, unverified until static extraction
            m.eh_frame_hdr = m.eh_frame_hdr ? Segment{} : seg;
            continue;
        }
        if (kind != 1 && kind != 2 && kind != 7) continue;
        auto align = seg.align = get(ph, 48);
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
    auto physical = [&](Segment s) {
        auto offset = translate(m, s.vaddr, s.filesz);
        if (wrapper.records.empty() && offset - wrapper.base != s.offset)
            throw std::runtime_error("segment_backing_mismatch");
        return offset;
    };
    if (m.tls && m.tls->filesz) m.tls->offset = physical(*m.tls);
    if (dynamic) inventory(m, file, range(file, physical(*dynamic), dynamic->filesz), counts, imports, plugin);
    return m;
}
}

Module inspect(Bytes file, bool main_program) {
    return parse(file, main_program, nullptr);
}

Module inspect_scoped(Bytes file, NativeImports& imports, bool main_program) {
    imports = {};
    return parse(file, main_program, nullptr, &imports);
}

bool valid_plugin_path(std::string_view path) {
    constexpr std::string_view root = "Media/Plugins/";
    return path.starts_with(root) && path.ends_with(".prx") && path.size() <= root.size() + 255 &&
           path.size() > root.size() + 4 && valid_name(path.substr(root.size(), path.size() - root.size() - 4));
}

Module inspect_plugin(Bytes file, NativeImports& imports) {
    imports = {};
    return parse(file, false, nullptr, &imports, true);
}

RelocationInventory count_relocations(Bytes file, NativeImports& imports) {
    RelocationInventory counts;
    imports = {};
    parse(file, true, &counts, &imports);
    return counts;
}

RelocationInventory count_relocations(Bytes file) {
    RelocationInventory counts;
    parse(file, true, &counts);
    return counts;
}
}
