#pragma once
#include "runtime/native_startup.hpp"
#include "services/direct_memory.hpp"
#include "services/shader.hpp"
#include <cstring>

namespace ps5::runtime {
// One header and one program, both allocated by the guest. Never infer
// their virtual addresses from the order of unrelated direct allocations.
class ShaderUpload {
    size_t index{};
    uint64_t physical{}, header{}, code{};
    bool ready{};
    uint64_t header_source{}, code_source{}, names{};
    services::Shader::Sizes sizes{};
public:
    auto copied() const { return sizes; }

    // The guest ELF contains six section headers. Check the program,
    // metadata and string table before accepting either direct allocation.
    bool begin(cpu::GuestMemory& memory, const LibcContinuation& limits, uint64_t base) {
        if (index) return false;
        ready = false;
        if (base < limits.image_begin || base >= limits.image_end) return false;
        const auto extent = limits.image_end - base;
        auto read = [&](uint64_t offset, auto& bytes) {
            return offset <= extent && bytes.size() <= extent - offset &&
                   memory.read(base + offset, bytes) == cpu::CopyResult::ok;
        };
        auto field = [](const auto& bytes, size_t pos, auto type) {
            std::memcpy(&type, bytes.data() + pos, sizeof(type));
            return type;
        };
        std::array<uint8_t, 64> elf{};
        if (!read(0, elf) || field(elf, 0, 0u) != 0x464c457f || elf[4] != 2 || elf[5] != 1 ||
            field(elf, 58, uint16_t{}) != 64 || field(elf, 60, uint16_t{}) != 6 ||
            field(elf, 62, uint16_t{}) != 5) return false;
        const auto table = field(elf, 40, uint64_t{});
        std::array<uint8_t, 6 * 64> sections{};
        if (!read(table, sections)) return false;
        uint64_t end = elf.size();
        auto section = [&](size_t i, unsigned kind, uint64_t& address, uint64_t& length) {
            const auto pos = i * 64;
            const auto start = field(sections, pos + 24, uint64_t{});
            length = field(sections, pos + 32, uint64_t{});
            if (field(sections, pos + 4, 0u) != kind || start < end || start >= table ||
                !length || length > 65536 || length > table - start) return false;
            address = base + start;
            end = start + length;
            return true;
        };
        uint64_t strings{};
        std::array<uint8_t, 29> prefix{};
        ready = section(1, 1, code_source, sizes.code) && section(2, 1, header_source, sizes.header) &&
               section(5, 3, names, strings) && strings >= prefix.size() && sizes.valid_pixel() &&
               read(names - base, prefix) && !prefix[0] && prefix[1] && !prefix[13] &&
               prefix[14] && !prefix[28] &&
               field(sections, 64, 0u) == 1 && field(sections, 128, 0u) == 14;
        return ready;
    }
    bool active() const { return index != 0; }

    bool accepts(std::span<const PlatformCall> sites, const cpu::Exit& exit, uint64_t ret) const {
        if (index >= sites.size()) return false;
        const auto& first = sites.front();
        return index || (first.return_pc == ret && first.trap_pc == exit.trap_pc && first.rsp == exit.state.rsp);
    }

    std::optional<PlatformCall> select(std::span<const PlatformCall> sites, const cpu::Exit& exit,
                                       uint64_t ret) const {
        if (!ready || index >= sites.size() || exit.reason != cpu::Reason::service) return {};
        auto call = sites[index];
        const auto& r = exit.state;
        if (ret != call.return_pc || exit.trap_pc != call.trap_pc ||
            r.rip != call.trap_pc + 1 || r.rsp != call.rsp) return {};
        switch (call.service) {
        case Service::direct_map:
            if (r.r8 != physical) return {};
            break;
        case Service::compare:
            call.output += names;
            if (r.rdi != call.output || r.rsi != call.source) return {};
            break;
        case Service::copy:
            call.source = code ? code_source : header_source;
            call.length = code ? sizes.code : sizes.header;
            call.output = code ? code : header;
            if (!call.output || r.rdi != call.output || r.rsi != call.source || r.rdx != call.length) return {};
            break;
        case Service::shader:
            if (!header || !code || r.rsi != header || r.rdx != code) return {};
            call.source = header;
            call.length = code;
            break;
        default: break;
        }
        return call;
    }

    void returned(const PlatformCall& call, uint64_t word, const services::DirectMemory& direct, cpu::Engine& engine) {
        if (call.service == Service::direct_allocate) physical = word;
        if (call.service == Service::direct_map) {
            if (!direct.mapped(word, call.length) || !engine.gpu_readable(word, call.length) ||
                word == header || code) throw std::runtime_error("invalid_shader_mapping");
            (header ? code : header) = word;
        }
        if (call.service == Service::shader) *this = {};
        else ++index;
    }
};
}
