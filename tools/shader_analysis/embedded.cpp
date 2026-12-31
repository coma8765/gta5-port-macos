// Offline extraction only. The loader validates the wrapper and maps file offsets.
#include "content/internal.hpp"
#include "loader/module.hpp"
#include <algorithm>
#include <array>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string_view>

namespace {
using ps5::content::detail::View;
using U32 = uint32_t;
using U64 = uint64_t;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

bool agc(View v) {
    return v.data.size() >= 96 && v.get<U32>(0) == 0x34333231 && v.get<U32>(4) == 24;
}

// AGC binary type, then the expected first SH register. Graphics halves
// are only accepted in independently named ELF sections, for decode only.
struct Stage { std::string_view name; U32 reg; };
constexpr std::array<Stage, 7> stages{{
    {"compute", 0x20c}, {"pixel", 8}, {"primitive", 0xc8}, {},
    {"gs_front", 0x8a}, {}, {"gs_back", 0xc8}
}};

struct Programs {
    const View file;
    size_t total = 0;
    std::map<size_t, std::pair<std::string_view, View>> rows;

    void add(std::string_view layout, View header, View code) {
        require(agc(header) && !header.get<U64>(16) && header.data.size() % 8 == 0 &&
                header.get<U32>(64) == header.data.size() && code.data.size() == header.get<U32>(68) &&
                !code.data.empty() && code.data.size() <= 524288 && code.data.size() % 16 == 0,
                "inconsistent shader allocation");
        const auto type = header.data[90], count = header.data[92];
        const auto rel = header.get<U64>(32);
        require(type < stages.size() && !stages[type].name.empty() &&
                (type < 3 || layout == "embedded_elf") &&
                count >= 2 && rel >= 64 && rel <= header.data.size() - 32,
                "unsupported shader registration");
        const auto pairs = header.slice(32 + rel, 8 * count);
        const auto lo = stages[type].reg;
        // A GS front starts with RSRC1/2 and transfers to the back half
        // using the S6 handoff recognized by AnyPS5 ShaderFusion.
        const bool front = type == 4;
        require(pairs.get<U32>(0) == lo && pairs.get<U32>(8) == lo+1 &&
                (front || (!pairs.get<U32>(4) && !pairs.get<U32>(12))),
                "unsupported program register pair or entry offset");
        bool end = false;
        for (size_t i = 0; i < code.data.size(); i += 4) {
            const auto op = code.get<U32>(i);
            if (front ? ((op == 0xbefd2106 || op == 0xbe802006) && i+4 < code.data.size() &&
                         code.get<U32>(i+4) == 0xbf9f0000) : op == 0xbf810000) {
                end = true;
                break;
            }
        }
        require(end, "missing end marker");
        total += code.data.size();
        const size_t offset = header.data.data() - file.data.data();
        require(total <= file.data.size() && rows.size() < 65536 &&
                rows.emplace(offset, std::make_pair(layout, code)).second, "ambiguous shader allocations");
    }

    void elf(View image) {
        const auto count = image.get<uint16_t>(60), names = image.get<uint16_t>(62);
        require(image.get<uint16_t>(4) == 0x102 && image.get<uint16_t>(58) == 64 &&
                count <= 256 && names < count, "unsupported AMDGPU ELF");
        const auto sections = image.slice(image.get<U64>(40), 64 * count);
        auto body = [&](size_t i) {
            return image.slice(sections.get<U64>(64*i+24), sections.get<U64>(64*i+32));
        };
        const auto strings = body(names);
        std::optional<View> header, code;
        for (size_t i = 0; i < count; ++i) {
            const auto pos = sections.get<U32>(64*i);
            require(pos < strings.data.size(), "invalid section name");
            const auto name = strings.data.subspan(pos);
            auto matches = [&](std::string_view key) {
                return name.size() > key.size() && !name[key.size()] &&
                       !std::memcmp(name.data(), key.data(), key.size());
            };
            if (matches(".shader_header")) {
                require(!header, "duplicate shader header");
                header = body(i);
            } else if (matches(".shader_text")) {
                require(!code, "duplicate shader code");
                code = body(i);
            }
        }
        if (!header && !code) return;
        require(header && code && code->data.data()+code->data.size() <= header->data.data(),
                "incomplete or overlapping shader sections");
        add("embedded_elf", *header, *code);
    }

    void tables(View segment, U64 address, const std::map<U64, U64>& relocations) {
        // This layout puts the header array at segment start. The next
        // relative pointer identifies a separate 256-byte aligned code array.
        if (!agc(segment)) return;
        // Distinct references may repeat the same pair, or also point at
        // the exact end of the padded array. Verify that endpoint below.
        std::set<size_t> offsets;
        for (const auto& [target, value] : relocations) {
            if (value != address || target > UINT64_MAX-8) continue;
            const auto next = relocations.find(target+8);
            if (next == relocations.end() || next->second <= address ||
                next->second-address >= segment.data.size()) continue;
            offsets.insert(next->second-address);
            require(offsets.size() <= 2, "ambiguous shader tables");
        }
        require(!offsets.empty() && *offsets.begin() % 256 == 0, "missing shader code table");
        const auto start = *offsets.begin();
        size_t pos = 0, cursor = start;
        std::optional<uint8_t> fill;
        while (pos < start) {
            const auto head = segment.slice(pos, start-pos);
            if (!agc(head)) {
                require(std::ranges::all_of(head.data, [](auto b){ return b == 0; }),
                        "unrecognized shader header gap");
                break;
            }
            const auto bytes = head.get<U32>(64), size = head.get<U32>(68);
            add("paired_tables", head.slice(0, bytes), segment.slice(cursor, size));
            pos += bytes;
            cursor += size;
            const bool more = agc(segment.slice(pos, start-pos));
            const auto pad = segment.slice(cursor, (256 - (size % 256)) % 256);
            // Interior alignment gaps use one fill convention throughout
            // a table. The final gap must always be zero-filled.
            if (more && !pad.data.empty() && !fill) {
                fill = pad.data.front();
                require(*fill == 0 || *fill == 0xcc, "unexpected shader code padding");
            }
            const auto expected = more ? fill.value_or(0) : 0;
            require(std::ranges::all_of(pad.data, [expected](auto b){ return b == expected; }),
                    "unexpected shader code padding");
            cursor += pad.data.size();
        }
        require(offsets.size() == 1 || *offsets.rbegin() == cursor, "ambiguous shader tables");
    }

    void scan() {
        const auto module = ps5::loader::inspect(file.data);
        std::map<U64, U64> relocations;
        for (const auto& r : module.relative)
            if (r.addend >= 0)
                require(relocations.emplace(r.vaddr, r.addend).second, "duplicate relative target");
        for (const auto& seg : module.segments) {
            auto segment = file.slice(seg.offset, seg.filesz);
            tables(segment, seg.vaddr, relocations);
            std::string_view bytes(reinterpret_cast<const char*>(segment.data.data()), seg.filesz);
            // Tagged inline records can start at any byte. Both lengths
            // must agree with the AGC header and fit in the same segment.
            constexpr std::string_view tag{"sgaProg\0", 8};
            for (size_t i = 0; (i = bytes.find(tag, i)) != bytes.npos; i += tag.size()) {
                if (bytes.size()-i < 16) continue;
                const auto payload = segment.slice(i+16, bytes.size()-i-16);
                if (!agc(payload)) continue;
                const auto h = segment.get<U32>(i+8), n = segment.get<U32>(i+12);
                add("inline_program", payload.slice(0, h), payload.slice(h, n));
                i += 8 + size_t(h) + n;
            }
            for (size_t i = 0; (i = bytes.find("\x7f" "ELF", i)) != bytes.npos; i += 4) {
                auto image = segment.slice(i, seg.filesz-i);
                if (image.data.size() >= 64 && image.get<uint16_t>(18) == 224) elf(image);
            }
        }
    }
};
}

void scan_embedded(const std::filesystem::path& path) {
    const auto tree = ps5::content::open_tree(path.filename() == "eboot.bin" ? path.parent_path() : path);
    const auto entry = tree->stat("eboot.bin");
    require(entry && !entry->directory, "missing eboot.bin");
    const auto bytes = ps5::content::read_snapshot(*tree, "eboot.bin", entry->size);
    Programs programs{View{bytes}};
    programs.scan();
    // Length-prefixed private pipe to the driver. No executable or shader dump on disk.
    for (const auto& [h, row] : programs.rows) {
        const auto& [layout, body] = row;
        std::cout << stages[bytes[h+90]].name << ' ' << layout << ' ' << h << ' '
                  << body.data.data()-bytes.data() << ' ' << body.data.size() << '\n';
        std::cout.write(reinterpret_cast<const char*>(body.data.data()), body.data.size());
    }
}
