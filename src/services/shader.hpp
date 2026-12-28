#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <bitset>
#include <cstring>
#include <map>
#include <optional>

namespace ps5::services {
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libSceAgc.txt#L145
inline constexpr auto shader_nid = "f3dg2CSgRKY";

inline bool shader_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceAgc.prx", shader_nid);
}

// sceAgcCreateShader builds its object in the caller's header. The guest
// receives that address, never a host pointer. No code is executed here.
// https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L19359-L19382
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/SceShaders.hpp#L6-L89
class Shader {
public:
    static constexpr size_t header_bytes = 376, code_bytes = 800, max_header = 392;
    struct Sizes {
        uint64_t header, code;
        bool valid_pixel() const {
            return header >= 360 && header <= max_header && header % 8 == 0 &&
                   code && code <= 65536 && code % 16 == 0;
        }
    };
    struct Record {
        uint64_t header, code;
        uint8_t type;
    };

    // Indexed by binary type. Zero entries have no verified LO/HI pair.
    static constexpr std::array<uint32_t, 8> program_registers{0x20c, 8, 0xc8, 0x148, 0, 0, 0x88, 0x108};
    using ProgramPair = std::array<uint32_t, 4>; // LO register/value, HI register/value
    struct Program {
        Record record;
        Sizes sizes;
    };

private:
    static_assert(std::endian::native == std::endian::little);
    using Image = std::array<uint8_t, max_header>;
    static constexpr Sizes pixel{368, 400};
    struct Entry {
        Sizes sizes;
        Record record;
        Image relocated;
        ProgramPair program{};
    };
    std::map<uint64_t, Entry> live_;

    static ProgramPair relocate(Image& image, uint64_t header, uint64_t code, Sizes sizes) {
        auto read = [&]<class T>(size_t offset, T& value) {
            std::memcpy(&value, image.data() + offset, sizeof(T));
        };
        auto word = [&](size_t pos) { uint32_t v; read(pos, v); return v; };
        auto half = [&](size_t pos) { uint16_t v; read(pos, v); return v; };
        auto put = [&](size_t pos, auto value) {
            std::memcpy(image.data() + pos, &value, sizeof(value));
        };
        uint64_t old_code;
        read(16, old_code);
        if (word(0) != 0x34333231 || word(4) != 0x18 || old_code)
            throw std::runtime_error("unsupported_shader_header");

        // All relative pointers are based at their own 64-bit field. Restrict
        // the profile to disjoint sections after the 96-byte fixed header.
        // Empty arrays can point one past the image, as on hardware.
        std::bitset<max_header> used;
        auto resolve = [&](size_t pos, uint64_t length, size_t alignment) -> size_t {
            uint64_t relative;
            read(pos, relative);
            if (!relative && !length) return 0;
            if (!relative || relative > sizes.header - pos)
                throw std::runtime_error("invalid_shader_pointer");
            const auto start = pos + relative;
            if (start < 96 || start % alignment || length > sizes.header - start)
                throw std::runtime_error("invalid_shader_pointer");
            for (auto i = start; i < start + length; ++i) {
                if (used.test(i)) throw std::runtime_error("overlapping_shader_sections");
                used.set(i);
            }
            put(pos, header + start);
            return start;
        };
        const auto user = resolve(8, 56, 8);
        resolve(24, 8 * image[91], 4);
        const auto sh = resolve(32, 8 * image[92], 4);
        resolve(40, half(88), 4);
        resolve(48, 4ull * word(80), 4);
        resolve(56, 4u * half(86), 4);
        for (size_t i = 0; i < 5; ++i)
            resolve(user + 8 * i, 2u * half(user + 44 + 2 * i), 2);

        // Only stages with a measured consecutive program register pair.
        // https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L22875-L23180
        // https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceAgc/Shader/src/ShaderUtils.cpp#L24-L55
        const auto type = image[90];
        if (type >= program_registers.size() || !program_registers[type])
            throw std::runtime_error("unsupported_shader_type");
        size_t pair = 0;
        for (size_t i = 0; i < image[92]; ++i) {
            const auto pos = sh + 8 * i;
            if (word(pos) != program_registers[type]) continue;
            if (pair || i + 1 >= image[92] || word(pos + 8) != program_registers[type] + 1)
                throw std::runtime_error("invalid_shader_program");
            pair = pos;
        }
        if (!pair) throw std::runtime_error("invalid_shader_program");
        const auto hi = word(pair + 12);
        const auto offset = (uint64_t(word(pair + 4)) << 8) | (uint64_t(hi & 255) << 40);
        if (offset >= sizes.code) throw std::runtime_error("invalid_shader_program");
        const auto address = code + offset;
        put(pair + 4, uint32_t(address >> 8));
        put(pair + 12, (hi & 0xffffff00u) | uint32_t(address >> 40));
        put(16, code);
        ProgramPair program;
        read(pair, program);
        return program;
    }

public:
    const Record* lookup(uint64_t header) const {
        const auto it = live_.find(header);
        return it == live_.end() ? nullptr : &it->second.record;
    }

    // Recheck the relocated metadata before consuming guest register lists.
    // Only the extent validated at creation determines the checked read.
    const Record* verified(cpu::GuestMemory& memory, uint64_t header) const {
        const auto it = live_.find(header);
        if (it == live_.end()) return nullptr;
        const auto& entry = it->second;
        Image current{};
        if (memory.read(header, std::span(current).first(entry.sizes.header)) != cpu::CopyResult::ok ||
            current != entry.relocated) return nullptr;
        return &entry.record;
    }

    // Match complete register pairs, including HI flags, from the relocated
    // image. Multiple headers can share code. An ambiguous match cannot prove
    // either the original allocation extent or the header identity.
    // Inventory only. The caller must still verify the live header.
    std::optional<Program> registered_program(const ProgramPair& pair) const {
        const Entry* match = nullptr;
        for (const auto& [header, entry] : live_) {
            if (entry.program != pair) continue;
            if (match) return std::nullopt;
            match = &entry;
        }
        if (!match) return std::nullopt;
        return Program{match->record, match->sizes};
    }

    std::optional<Program> verified_program(cpu::GuestMemory& memory, const ProgramPair& pair) const {
        auto program = registered_program(pair);
        if (!program || !verified(memory, program->record.header)) return std::nullopt;
        return program;
    }

    // Caller gates on AGC initialization and checks both direct mappings.
    // Alignment, allocation and size checks are this profile's restrictions.
    uint32_t create(cpu::GuestMemory& memory, uint64_t output, uint64_t header, uint64_t code,
                    auto&& mapped, std::optional<Sizes> copied = std::nullopt) {
        // Variable pixel headers require independently checked copies.
        if (copied && !copied->valid_pixel())
            throw std::runtime_error("unsupported_shader_header");
        return create_checked(memory, output, header, code, mapped, copied, std::nullopt);
    }

    // The live profile pins the sizes and stage independently of the guest
    // header. These image sections can occupy the same 64 KiB page.
    uint32_t create_embedded(cpu::GuestMemory& memory, uint64_t output, uint64_t header, uint64_t code,
                             Sizes sizes, uint8_t type, auto&& mapped) {
        const bool known = (type == 0 && (sizes.header == 304 || sizes.header == 328)) ||
                           (type == 1 && sizes.header == 344) || (type == 2 && sizes.header == 352);
        if (!known || sizes.code < 160 || sizes.code > 1232 || sizes.code % 16)
            throw std::runtime_error("unsupported_shader_header");
        return create_checked(memory, output, header, code, mapped, sizes, type);
    }

private:
    uint32_t create_checked(cpu::GuestMemory& memory, uint64_t output, uint64_t header, uint64_t code,
                            auto& mapped, std::optional<Sizes> expected, std::optional<uint8_t> embedded) {
        constexpr uint64_t end = 1ull << 48;
        auto fits = [&](uint64_t base, size_t bytes) {
            return base && base <= end - bytes && (embedded || (base & 0xffff) + bytes <= 0x10000);
        };
        auto aliases = [&](uint64_t address, size_t length) {
            return output < address + length && address < output + 8;
        };
        auto overlaps = [](uint64_t a, size_t n, uint64_t b, size_t m) {
            return a < b + m && b < a + n;
        };
        const auto minimum_code = expected ? expected->code : pixel.code;
        constexpr size_t fixed = 96;
        if (!output || output % 8 || output > end - 8 ||
            !fits(header, fixed) || header % 8 || !fits(code, minimum_code) || code % 256 ||
            (!embedded && (header >> 16) == (code >> 16)) || aliases(header, fixed) ||
            aliases(code, minimum_code) || !mapped(header, fixed))
            throw std::runtime_error("invalid_shader_mapping");
        Image original{};
        if (memory.read(header, std::span(original).first(fixed)) != cpu::CopyResult::ok)
            throw std::runtime_error("shader_header_unreadable");
        Sizes sizes{};
        std::memcpy(&sizes.header, original.data() + 64, 4);
        std::memcpy(&sizes.code, original.data() + 68, 4);
        if (expected) {
            if (sizes.header != expected->header || sizes.code != expected->code)
                throw std::runtime_error("unsupported_shader_header");
        } else if ((sizes.header != header_bytes || sizes.code != code_bytes) &&
                   (sizes.header != pixel.header || sizes.code != pixel.code)) {
            throw std::runtime_error("unsupported_shader_header");
        }
        if ((expected || sizes.header == pixel.header) && original[90] != embedded.value_or(1))
            throw std::runtime_error("unsupported_shader_type");
        if (!fits(header, sizes.header) || !fits(code, sizes.code) ||
            overlaps(header, sizes.header, code, sizes.code) ||
            aliases(header, sizes.header) || aliases(code, sizes.code) ||
            !mapped(header, sizes.header) || !mapped(code, sizes.code))
            throw std::runtime_error("invalid_shader_mapping");

        for (const auto& [base, item] : live_) {
            if (aliases(base, item.sizes.header) || aliases(item.record.code, item.sizes.code) ||
                (header != base && overlaps(header, sizes.header, base, item.sizes.header)) ||
                overlaps(code, sizes.code, base, item.sizes.header) ||
                overlaps(header, sizes.header, item.record.code, item.sizes.code))
                throw std::runtime_error("invalid_shader_mapping");
        }

        if (memory.read(header + fixed, std::span(original).subspan(fixed, sizes.header - fixed)) != cpu::CopyResult::ok)
            throw std::runtime_error("shader_header_unreadable");
        const auto pointer = std::bit_cast<std::array<uint8_t, 8>>(header);
        auto publish = [&] {
            if (memory.write(output, pointer) != cpu::CopyResult::ok)
                throw std::runtime_error("shader_output_unwritable");
        };
        if (auto it = live_.find(header); it != live_.end()) {
            if (it->second.record.code != code || it->second.relocated != original)
                throw std::runtime_error("shader_changed");
            publish();
            return 0;
        }

        Entry entry{sizes, {header, code, original[90]}, original};
        entry.program = relocate(entry.relocated, header, code, sizes);
        // Allocate session state before changing guest memory. Guest execution
        // is paused, so the checked header write can be undone if publication fails.
        live_.emplace(header, entry);
        bool written = false;
        try {
            if (memory.write(header, std::span(entry.relocated).first(sizes.header)) != cpu::CopyResult::ok)
                throw std::runtime_error("shader_header_unwritable");
            written = true;
            publish();
        } catch (...) {
            live_.erase(header);
            if (written && memory.write(header, std::span(original).first(sizes.header)) != cpu::CopyResult::ok)
                throw std::runtime_error("shader_rollback_failed");
            throw;
        }
        return 0;
    }
};
}
