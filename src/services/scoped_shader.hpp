#pragma once

#include "services/shader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ps5::services {
// AnyPS5 7251c7a8 core/libs/SceShaders.hpp and libSceAgc/Shader/src/
// {CreateShader,ShaderUtils}.cpp. Register guest metadata only. The caller
// proves ownership of each extent. This does not compile or execute code.
class ScopedShader {
    friend struct ScopedFusion;
    static constexpr size_t fixed = 96, max_header = 64 * 1024, max_code = 4 * 1024 * 1024;
    size_t max_metadata = 16u << 20, max_entries = 4096;
    static constexpr uint64_t end = 1ull << 48;
    using Image = std::vector<uint8_t>;
    struct Entry {
        Shader::Record record;
        uint32_t code_size;
        Image image;
        Shader::ProgramPair pair{}; // derived, not part of the checkpoint
        template<class A> void checkpoint(A& ar) { ar(record, code_size, image); }
    };
    std::map<uint64_t, Entry> live;
    // Optional lookup hint only. Recheck both halves and every linked
    // byte before reuse. Registered programs themselves are checkpointed.
    std::map<std::pair<uint64_t,uint64_t>,uint64_t> fusions;
    size_t retained{};

    // Headers are disjoint. Code may be shared, nested, partially
    // overlapping or rebased. Store both endpoints per registration.
    using Endpoint = std::pair<uint64_t,uint64_t>; // address, header
    struct Ranges { std::set<Endpoint> starts, ends; };
    std::array<Ranges, std::bit_width(max_code)> ranges;
    std::set<std::pair<Shader::ProgramPair,uint64_t>> programs;

    bool hits_header(uint64_t at, size_t n, uint64_t except = 0) const {
        auto it = live.lower_bound(at);
        if (it != live.begin()) {
            const auto& [base, item] = *std::prev(it);
            if (base != except && base + item.image.size() > at) return true;
        }
        if (it != live.end() && it->first == except) ++it;
        return it != live.end() && it->first < at + n;
    }

    bool hits_code(uint64_t at, size_t n) const {
        for (size_t i = 2; i < ranges.size(); ++i) {
            const auto& [starts, ends] = ranges[i];
            if (starts.empty() || starts.begin()->first >= at + n || ends.rbegin()->first <= at) continue;
            // For W <= length < 2W, any start in (at-W, at+n) hits.
            // An earlier start can hit only by ending in (at, at+W],
            // and every such end implies a start at or before at.
            const uint64_t width = 1ull << i;
            auto start = starts.lower_bound({at < width ? 0 : at-width+1, 0});
            if (start != starts.end() && start->first < at+n) return true;
            auto stop = ends.lower_bound({at+1, 0});
            if (stop != ends.end() && stop->first <= at+width) return true;
        }
        return false;
    }

    void index(const Entry& entry, bool insert) {
        const auto [header, code, type] = entry.record;
        auto& bucket = ranges[std::bit_width(entry.code_size)-1];
        auto update = [&](auto& values, auto key) {
            if (insert) values.emplace(key, header);
            else values.erase({key, header});
        };
        update(bucket.starts, code);
        update(bucket.ends, code+entry.code_size);
        if (entry.pair[0]) update(programs, entry.pair);
    }

    static bool overlaps(uint64_t a, size_t n, uint64_t b, size_t m) {
        return a < b + m && b < a + n;
    }

    template<class T>
    static T get(std::span<const uint8_t> image, size_t pos) {
        T value;
        std::memcpy(&value, image.data() + pos, sizeof(value));
        return value;
    }

    static Shader::ProgramPair relocate(Image& image, uint64_t header, uint64_t code, uint64_t previous) {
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
        const auto lo = Shader::program_registers[type];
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

    static Shader::ProgramPair validate(uint64_t header, const Entry& item) {
        const auto [base, code, type] = item.record;
        const auto& image = item.image;
        const auto size = image.size();
        if (size < fixed || size > max_header || !item.code_size || item.code_size > max_code ||
            item.code_size % 4 || !header || header != base || header % 8 || header > end - size ||
            !code || code % 256 || code > end - item.code_size ||
            overlaps(header, size, code, item.code_size) || image[90] != type ||
            get<uint32_t>(image, 0) != 0x34333231 || get<uint32_t>(image, 4) != 0x18 ||
            get<uint32_t>(image, 64) != size || get<uint32_t>(image, 68) != item.code_size)
            throw std::runtime_error("invalid_shader_registration");
        Image checked = image;
        const auto pair = relocate(checked, header, code, code);
        if (checked != image) throw std::runtime_error("invalid_shader_registration");
        return pair;
    }

public:
    ScopedShader() = default;
    explicit ScopedShader(bool large_mappings) {
        if (large_mappings) {
            max_metadata = 64u << 20;
            max_entries = 65536;
        }
    }

    template<class A> void checkpoint(A& ar) {
        if (!ar.loading()) { ar(live, retained); return; }
        // Preserve the map wire layout. Bound counts before allocation and
        // rebuild indexes from checked records, never from saved index data.
        ScopedShader restored;
        restored.max_entries = max_entries;
        restored.max_metadata = max_metadata;
        uint64_t count{};
        ar(count);
        if (count > max_entries) throw std::runtime_error("checkpoint_shader_limit");
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t header{}, size{};
            Entry item{};
            ar(header, item.record, item.code_size, size);
            if (size < fixed || size > max_header || size > max_metadata - restored.retained)
                throw std::runtime_error("checkpoint_shader_limit");
            item.image.resize(size);
            ar.bytes(item.image.data(), size);
            item.pair = validate(header, item);
            if (restored.hits_header(header,size) || restored.hits_code(header,size) ||
                restored.hits_header(item.record.code,item.code_size))
                throw std::runtime_error("checkpoint_shader_alias");
            restored.index(item, true);
            restored.live.emplace(header, std::move(item));
            restored.retained += size;
        }
        size_t total{};
        ar(total);
        if (total != restored.retained) throw std::runtime_error("checkpoint_shader_size");
        *this = std::move(restored);
    }

    // A paused capture can use these bounds to locate an entry point inside
    // a registered allocation. The caller must reread and verify guest bytes.
    template<class Visitor> void for_each_shader(Visitor&& visit) const {
        for (const auto& [header, item] : live)
            visit(item.record, item.code_size, std::span<const uint8_t>(item.image));
    }

    // The linked program occupies the start of each allocation. The
    // registered header and all its sections form the final extent.
    uint64_t last_header_end(uint64_t address, uint64_t size) const {
        if (!address || !size || size > end || address > end-size)
            throw std::runtime_error("invalid_shader_mapping");
        auto it=live.lower_bound(address+size);
        if (it==live.begin()) return address;
        const auto& [base,item]=*std::prev(it);
        const uint64_t limit=base+item.image.size();
        if (limit<=address) return address;
        if (base<address || limit>address+size) throw std::runtime_error("invalid_shader_mapping");
        return limit;
    }

    const Shader::Record* lookup(uint64_t header) const {
        const auto it = live.find(header);
        return it == live.end() ? nullptr : &it->second.record;
    }

    // Different registered headers can share code. Resolve the full relocated
    // pair, including HI flags, before consulting guest memory. The caller
    // snapshots the code itself while the same submission remains paused.
    std::optional<Shader::Program> verified_program(cpu::GuestMemory& memory, Shader::ProgramPair pair,
                                                     auto&& owned, const char** failure = nullptr,
                                                     std::vector<uint8_t>* verified_header = nullptr) const {
        if (failure) *failure = nullptr;
        auto reject = [&](const char* reason) {
            if (failure) *failure = reason;
            return std::nullopt;
        };
        if (!pair[0] || pair[2] != pair[0] + 1) return reject("invalid_program_pair");
        const auto found = programs.lower_bound({pair, 0});
        if (found == programs.end() || found->first != pair) return reject("absent_program_pair");
        const auto next = std::next(found);
        if (next != programs.end() && next->first == pair) return reject("ambiguous_program_pair");
        const auto* match = &live.at(found->second);
        try {
            if (validate(found->second, *match) != pair) return reject("mismatched_program_pair");
        } catch (const std::runtime_error&) { return reject("invalid_shader_registration"); }
        if (!owned(match->record.header, match->image.size(), false)) return reject("unowned_shader_header");
        if (!owned(match->record.code, match->code_size, true)) return reject("unowned_shader_code");
        Image current(match->image.size());
        if (memory.read(match->record.header, current) != cpu::CopyResult::ok)
            return reject("unreadable_shader_header");
        if (current != match->image) return reject("changed_shader_header");
        if (verified_header) *verified_header = std::move(current);
        return Shader::Program{match->record, {match->image.size(), match->code_size}};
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
        if (hits_header(output,8) || hits_code(output,8) || hits_header(header,size,header) ||
            hits_header(code,bytes) || hits_code(header,size))
            throw std::runtime_error("invalid_shader_mapping");

        Image original(size);
        std::copy(prefix.begin(), prefix.end(), original.begin());
        if (size > fixed && memory.read(header + fixed, std::span(original).subspan(fixed)) != cpu::CopyResult::ok)
            throw std::runtime_error("shader_header_unreadable");
        if (previous != live.end() && previous->second.image != original)
            throw std::runtime_error("shader_changed");
        Image staged = original;
        const auto pair = relocate(staged, header, code, previous == live.end() ? 0 : previous->second.record.code);
        Entry pending{{header, code, prefix[90]}, bytes, std::move(staged), pair};

        // Allocate before touching guest memory. Keep a prior registration
        // intact until both writes succeed, including when rebasing code.
        auto [it, inserted] = live.try_emplace(header);
        const bool changed = inserted || it->second.record.code != code;
        bool written = false;
        try {
            if (changed) index(pending, true);
            if (pending.image != original) {
                if (memory.write(header, pending.image) != cpu::CopyResult::ok)
                    throw std::runtime_error("shader_header_unwritable");
                written = true;
            }
            const auto pointer = std::bit_cast<std::array<uint8_t, 8>>(header);
            if (memory.write(output, pointer) != cpu::CopyResult::ok)
                throw std::runtime_error("shader_output_unwritable");
        } catch (...) {
            if (changed) index(pending, false);
            if (inserted) live.erase(it);
            if (written && memory.write(header, original) != cpu::CopyResult::ok)
                throw std::runtime_error("shader_rollback_failed");
            throw;
        }
        if (inserted) retained += size;
        else if (changed) index(it->second, false);
        it->second = std::move(pending);
        return 0;
    }
};
}
