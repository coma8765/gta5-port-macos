#pragma once

#include "services/shader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ps5::services {
// AnyPS5 7251c7a8 core/libs/SceShaders.hpp and libSceAgc/Shader/src/
// {CreateShader,ShaderUtils}.cpp. Register guest metadata only. The caller
// proves ownership of each extent. This does not compile or execute code.
class ScopedShader {
    static constexpr size_t fixed = 96, max_header = 64 * 1024, max_code = 4 * 1024 * 1024;
    static constexpr size_t max_metadata = 16 * 1024 * 1024, max_entries = 4096;
    static constexpr uint64_t end = 1ull << 48;
    using Image = std::vector<uint8_t>;
    struct Entry {
        Shader::Record record;
        uint32_t code_size;
        Image image;
    };
    std::map<uint64_t, Entry> live;
    size_t retained{};

    static bool overlaps(uint64_t a, size_t n, uint64_t b, size_t m) {
        return a < b + m && b < a + n;
    }

    template<class T>
    static T get(std::span<const uint8_t> image, size_t pos) {
        T value;
        std::memcpy(&value, image.data() + pos, sizeof(value));
        return value;
    }

    static Shader::ProgramPair relocate(Image& image, uint64_t header, uint64_t code, uint64_t previous, bool secondary = false) {
        auto put = [&](size_t pos, auto value) {
            std::memcpy(image.data() + pos, &value, sizeof(value));
        };
        auto word = [&](size_t pos) { return get<uint32_t>(image, pos); };
        auto half = [&](size_t pos) { return get<uint16_t>(image, pos); };
        const uint8_t type = image[90];
        if (type > 8) throw std::runtime_error("unsupported_shader_type");
        if (get<uint64_t>(image, 16) != previous)
            throw std::runtime_error("unsupported_shader_header");

        // Six header fields and at most five nested arrays. A nested relative
        // displacement may point backwards. Validate before adding it.
        struct Section { size_t start, size; };
        std::array<Section, 11> sections{};
        size_t used = 0;
        auto resolve = [&](size_t pos, size_t bytes, size_t alignment) -> size_t {
            const auto raw = get<uint64_t>(image, pos);
            if (!raw && !bytes) return 0;
            const int64_t delta = std::bit_cast<int64_t>(raw);
            if (!raw || (!previous && (delta < -int64_t(pos) || delta > int64_t(image.size() - pos))))
                throw std::runtime_error("invalid_shader_pointer");
            const uint64_t start = previous ? raw - header : uint64_t(int64_t(pos) + delta);
            if (start < fixed || start > image.size() || start % alignment || bytes > image.size() - start)
                throw std::runtime_error("invalid_shader_pointer");
            if (bytes) {
                for (size_t i = 0; i < used; ++i)
                    if (overlaps(start, bytes, sections[i].start, sections[i].size))
                        throw std::runtime_error("overlapping_shader_sections");
                sections[used++] = {start, bytes};
            }
            put(pos, header + start);
            return start;
        };
        const auto user = resolve(8, get<uint64_t>(image, 8) ? 56 : 0, 8);
        resolve(24, 8u * image[91], 4);
        const auto sh = resolve(32, 8u * image[92], 4);
        resolve(40, half(88), 4);
        resolve(48, 4ull * word(80), 4);
        resolve(56, 4u * half(86), 4);
        if (user)
            for (size_t i = 0; i < 5; ++i)
                resolve(user + 8 * i, 2u * half(user + 44 + 2 * i), 2);

        put(16, code);
        // GS front, HS front and fetch shaders have no program pair.
        if (type == 4 || type == 5 || type == 8) return {};
        const auto lo = secondary ? 0x88u : Shader::program_registers[type];
        size_t pair = 0;
        for (size_t i = 0; i < image[92]; ++i) {
            const auto pos = sh + 8 * i;
            if (word(pos) == lo + 1) throw std::runtime_error("invalid_shader_program");
            if (word(pos) != lo) continue;
            if (pair || i + 1 == image[92] || word(pos + 8) != lo + 1)
                throw std::runtime_error("invalid_shader_program");
            pair = pos;
            ++i;
        }
        if (!pair) throw std::runtime_error("invalid_shader_program");
        const auto hi = word(pair + 12);
        const auto old = (uint64_t(hi & 255) << 40) | (uint64_t(word(pair + 4)) << 8);
        if (old < previous || old - previous >= word(68))
            throw std::runtime_error("invalid_shader_program");
        const auto entry = code + (old - previous);
        put(pair + 4, uint32_t(entry >> 8));
        put(pair + 12, (hi & 0xffffff00u) | uint32_t(entry >> 40));
        return {lo, word(pair + 4), lo + 1, word(pair + 12)};
    }

public:
    template<class A> void checkpoint(A& ar) { ar(live, retained); }

    // Read-only runtime-owned shader data lives above the loader and
    // below worker stacks. Each program has its own page-aligned mapping.
    // Its exact extent is recovered from the existing checkpoint registry.
    static constexpr uint64_t fusion_base = 0x100000000ull;
    static constexpr uint64_t fusion_limit = fusion_base + (64ull << 20);

    bool owns_fused(uint64_t address, size_t bytes, bool code) const {
        if (address < fusion_base || address >= fusion_limit || bytes > fusion_limit - address)
            return false;
        for (const auto& [header, item] : live) {
            if (item.record.type != 2 || header < fusion_base || header >= fusion_limit) continue;
            if (code ? item.record.code == address && bytes == item.code_size
                     : header == address && bytes == item.image.size()) return true;
        }
        return false;
    }

    // Adopt an already relocated internal GS image. The public result is
    // a shallow copy whose SH pointer refers to caller-owned scratch.
    void publish_fused(cpu::Engine& engine, uint64_t header, uint64_t code,
                       Image image, std::span<const uint8_t> program, auto&& publish) {
        constexpr size_t page = 16384;
        if (code < fusion_base || code >= fusion_limit || code % page ||
            program.empty() || program.size() > max_code || program.size() % 4 ||
            header != code + ((program.size()+7)&~size_t(7)) ||
            image.size() < fixed || image.size() > max_header || header + image.size() > fusion_limit ||
            image[90] != 2 || get<uint32_t>(image,0) != 0x34333231 || get<uint32_t>(image,4) != 0x18 ||
            get<uint32_t>(image,64) != image.size() || get<uint32_t>(image,68) != program.size() ||
            live.size() >= max_entries || retained > max_metadata - image.size())
            throw std::runtime_error("invalid_fused_allocation");
        Image checked = image;
        relocate(checked,header,code,code);
        relocate(checked,header,code,code,true);
        if (checked != image) throw std::runtime_error("invalid_fused_relocation");
        const auto extent = (header + image.size() - code + page-1) & ~(page-1);
        auto [it,inserted] = live.try_emplace(header,Entry{{header,code,2},uint32_t(program.size()),std::move(image)});
        if (!inserted) throw std::runtime_error("duplicate_fused_allocation");
        bool mapped = false;
        try {
            engine.map(code,extent,6);
            mapped = true;
            if (engine.memory().write(code,program) != cpu::CopyResult::ok ||
                engine.memory().write(header,it->second.image) != cpu::CopyResult::ok)
                throw std::runtime_error("fused_shader_write_failed");
            engine.protect_data(code,extent,4);
            publish();
        } catch (...) {
            live.erase(it);
            if (mapped) engine.unmap_data(code,extent);
            throw;
        }
        retained += it->second.image.size();
    }

    // A paused capture can use these bounds to locate an entry point inside
    // a registered allocation. The caller must reread and verify guest bytes.
    template<class Visitor> void for_each_shader(Visitor&& visit) const {
        for (const auto& [header, item] : live)
            visit(item.record, item.code_size, std::span<const uint8_t>(item.image));
    }

    const Shader::Record* lookup(uint64_t header) const {
        const auto it = live.find(header);
        return it == live.end() ? nullptr : &it->second.record;
    }

    // Different registered headers can share code. Resolve the full relocated
    // pair, including HI flags, before consulting guest memory. The caller
    // snapshots the code itself while the same submission remains paused.
    std::optional<Shader::Program> verified_program(cpu::GuestMemory& memory, Shader::ProgramPair pair,
                                                     auto&& owned) const {
        if (!pair[0] || pair[2] != pair[0] + 1) return std::nullopt;
        const auto entry = (uint64_t(pair[3] & 255) << 40) | (uint64_t(pair[1]) << 8);
        const Entry* match = nullptr;
        for (const auto& [header, item] : live) {
            const auto [base, code, type] = item.record;
            const bool secondary = pair[0] == 0x88 && type == 2 && code >= fusion_base &&
                code < fusion_limit && header == code + ((item.code_size + 7ull) & ~7ull);
            if (type >= Shader::program_registers.size() || (!secondary && Shader::program_registers[type] != pair[0]) ||
                entry < code || entry - code >= item.code_size) continue;
            const auto& image = item.image;
            const auto size = image.size();
            if (size < fixed || size > max_header || item.code_size > max_code || item.code_size % 4 ||
                !header || header != base || header % 8 || header > end - size ||
                !code || code % 256 || code > end - item.code_size ||
                overlaps(header, size, code, item.code_size) || image[90] != type ||
                get<uint32_t>(image, 0) != 0x34333231 || get<uint32_t>(image, 4) != 0x18 ||
                get<uint32_t>(image, 64) != size || get<uint32_t>(image, 68) != item.code_size)
                return std::nullopt;
            // Revalidate the stored section bounds and program offset without
            // rebasing or extending the checkpoint's registry representation.
            Image checked = image;
            try {
                const auto primary = relocate(checked,header,code,code);
                if ((secondary ? relocate(checked,header,code,code,true) : primary) != pair) continue;
            } catch (const std::runtime_error&) {
                return std::nullopt;
            }
            if (checked != image || match) return std::nullopt;
            match = &item;
        }
        if (!match || !owned(match->record.header, match->image.size(), false) ||
            !owned(match->record.code, match->code_size, true)) return std::nullopt;
        Image current(match->image.size());
        if (memory.read(match->record.header, current) != cpu::CopyResult::ok || current != match->image)
            return std::nullopt;
        return Shader::Program{match->record, {current.size(), match->code_size}};
    }

    // Two valid entry points from different programs must never combine
    // into a draw. Check both pairs even if a previous draw used this ES.
    static bool fused_address(uint32_t low, uint32_t high) {
        const uint64_t addr = (uint64_t(high & 255) << 40) | (uint64_t(low) << 8);
        return addr >= fusion_base && addr < fusion_limit;
    }
    bool fused_entries_match(cpu::GuestMemory& memory, uint32_t es, uint32_t es_hi,
                             uint32_t gs, uint32_t gs_hi) const {
        auto owned = [&](uint64_t a, size_t n, bool code) { return owns_fused(a,n,code); };
        const auto front = verified_program(memory,{0xc8,es,0xc9,es_hi},owned);
        const auto back = verified_program(memory,{0x88,gs,0x89,gs_hi},owned);
        return front && back && front->record.header == back->record.header &&
               front->record.code == back->record.code;
    }

    uint32_t create(cpu::GuestMemory& memory, uint64_t output, uint64_t header, uint64_t code,
                    auto&& owned) {
        static_assert(std::endian::native == std::endian::little);
        if (!output || output % 8 || output > end - 8 || !header || header % 8 ||
            header > end - fixed || !code || code % 256 || code >= end || !owned(header, fixed, false))
            throw std::runtime_error("invalid_shader_mapping");
        std::array<uint8_t, fixed> prefix{};
        if (memory.read(header, prefix) != cpu::CopyResult::ok)
            throw std::runtime_error("shader_header_unreadable");
        const auto size = get<uint32_t>(prefix, 64), bytes = get<uint32_t>(prefix, 68);
        if (get<uint32_t>(prefix, 0) != 0x34333231 || get<uint32_t>(prefix, 4) != 0x18 ||
            size < fixed || size > max_header || !bytes || bytes % 4 || bytes > max_code)
            throw std::runtime_error("unsupported_shader_header");
        auto aliases = [&](uint64_t addr, size_t n) { return overlaps(output, 8, addr, n); };
        if (header > end - size || code > end - bytes || overlaps(header, size, code, bytes) ||
            aliases(header, size) || aliases(code, bytes) ||
            !owned(header, size, false) || !owned(code, bytes, true))
            throw std::runtime_error("invalid_shader_mapping");
        const auto previous = live.find(header);
        if (previous == live.end() && (live.size() >= max_entries || size > max_metadata - retained))
            throw std::runtime_error("shader_registration_limit");
        for (const auto& [base, item] : live) {
            if (aliases(base, item.image.size()) || aliases(item.record.code, item.code_size) ||
                (base != header && overlaps(header, size, base, item.image.size())) ||
                overlaps(code, bytes, base, item.image.size()) ||
                overlaps(header, size, item.record.code, item.code_size))
                throw std::runtime_error("invalid_shader_mapping");
        }

        Image original(size);
        std::copy(prefix.begin(), prefix.end(), original.begin());
        if (size > fixed && memory.read(header + fixed, std::span(original).subspan(fixed)) != cpu::CopyResult::ok)
            throw std::runtime_error("shader_header_unreadable");
        if (previous != live.end() && previous->second.image != original)
            throw std::runtime_error("shader_changed");
        Image staged = original;
        relocate(staged, header, code, previous == live.end() ? 0 : previous->second.record.code);

        // Allocate before touching guest memory. Keep a prior registration
        // intact until both writes succeed, including when rebasing code.
        auto [it, inserted] = live.try_emplace(header);
        bool written = false;
        try {
            if (staged != original) {
                if (memory.write(header, staged) != cpu::CopyResult::ok)
                    throw std::runtime_error("shader_header_unwritable");
                written = true;
            }
            const auto pointer = std::bit_cast<std::array<uint8_t, 8>>(header);
            if (memory.write(output, pointer) != cpu::CopyResult::ok)
                throw std::runtime_error("shader_output_unwritable");
        } catch (...) {
            if (inserted) live.erase(it);
            if (written && memory.write(header, original) != cpu::CopyResult::ok)
                throw std::runtime_error("shader_rollback_failed");
            throw;
        }
        if (inserted) retained += size;
        it->second = {{header, code, prefix[90]}, bytes, std::move(staged)};
        return 0;
    }
};
}
