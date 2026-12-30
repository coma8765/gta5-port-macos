#pragma once

#include "runtime/agc_submission.hpp"
#include "scoped_indirect.hpp"
#include "scoped_image_store.hpp"
#include "scoped_extra_inputs.hpp"
#include <map>
#include "services/scoped_map.hpp"
#include "services/scoped_shader.hpp"

#include <algorithm>
#include <cstring>

namespace ps5::runtime::live_profile {
// A relocated shader header carries an absolute SH pointer and a count
// of register/value pairs. Only complete pairs inside that section can
// share the verified header snapshot.
inline bool scoped_shader_table(const gpu::Resource& header, uint64_t address, size_t size) {
    const auto n = header.bytes.size();
    if (n < 96 || n > 65536 || !header.address || header.address > UINT64_MAX - n || !size || size % 8)
        return false;
    auto field = [&](size_t at, auto value) {
        std::memcpy(&value, header.bytes.data() + at, sizeof(value));
        return value;
    };
    const auto start = field(32, uint64_t{});
    const size_t bytes = 8u * header.bytes[92];
    return field(0, uint32_t{}) == 0x34333231 && field(4, uint32_t{}) == 0x18 &&
           field(64, uint32_t{}) == n && start >= header.address + 96 && !(start % 4) &&
           bytes <= n && start - header.address <= n - bytes &&
           address >= start && !((address - start) % 8) && size <= bytes && address - start <= bytes - size;
}

struct ScopedDispatchState {
    size_t offset;
    std::array<uint32_t, scoped_extra_words> code;
    std::array<uint32_t, 16> user;
    std::array<bool, 16> present;
    std::array<uint32_t, 3> threads;
    uint32_t resource2;
    uint32_t resource1{};
    bool leading_grid{}; // Direct launch preceding a separately bound delayed grid.
};

// Failure diagnostics may inspect the first direct dispatch only. Never
// follow a predicate, jump or user descriptor in this mode.
struct ScopedComputeProbe {
    services::Shader::ProgramPair pair{};
    uint32_t resource1{};
    const char* failure{};
    size_t offset{};
    gpu::BufferRange table{}, header{}, code{};
    std::array<uint32_t, 3> threads{};
    uint32_t resource2{};
    std::array<uint32_t, 16> user{};
    std::array<bool, 16> present{};

    // Retain only compute state, never table payloads or pointed-to data.
    void observe(uint32_t reg, uint32_t value) {
        if (reg >= 0x207 && reg <= 0x209) threads[reg - 0x207] = value;
        if (reg == 0x212) resource1 = value;
        if (reg == 0x213) resource2 = value;
        if (reg >= 0x240 && reg < 0x240 + user.size()) {
            user[reg - 0x240] = value;
            present[reg - 0x240] = true;
        }
    }
};

// Ordered replay resolves table subranges. Indexed and chain consumers
// still require the exact packet intervals.
enum class ScopedTableLayout { exact, packed };

// Capture the paused input state, never the result of a predicate or a dispatch.
// A consumer must account for all earlier writes before using these snapshots.
inline void capture_scoped_state(cpu::Engine& engine, const services::ScopedMap& mappings,
                                 const services::ScopedShader& shaders, uint64_t descriptor,
                                 gpu::SubmissionCapture& capture, auto&& owned,
                                 std::vector<ScopedDispatchState>* dispatches = nullptr,
                                 ScopedComputeProbe* probe = nullptr,
                                 ScopedTableLayout layout = ScopedTableLayout::exact) {
    using Words = std::span<const uint32_t>;
    using Shader = services::Shader;
    enum class Kind { table, sh_table, child, predicate, header, code, constant };
    const bool pack = layout == ScopedTableLayout::packed;
    size_t remaining_payload = gpu::max_submission_bytes;
    const auto generation = mappings.generation();
    const Words root = capture.commands.words;
    if (!capture.resources.empty() || !capture.vertex.words.empty() || !capture.fragment.words.empty() ||
        root.empty() || root.size() > gpu::max_submission_words)
        throw std::runtime_error("invalid_scoped_capture");
    std::vector<gpu::BufferRange> ranges;
    std::vector<Kind> kinds;
    std::vector<gpu::Resource> staged;
    auto snapshot = [&](uint64_t at, size_t n, Kind kind,
                        std::vector<uint8_t> verified_header = {}) -> std::span<const uint8_t> {
        if (!at || at % 4 || !n || at > UINT64_MAX - n ||
            (descriptor && (at >= descriptor ? at - descriptor < 16 : descriptor - at < n)))
            throw std::runtime_error("invalid_scoped_resource");
        if (kind != Kind::header && kind != Kind::code && !mappings.gpu_readable(engine, at, n))
            throw std::runtime_error("unowned_scoped_resource");
        gpu::Resource incoming{at, std::move(verified_header)};
        if (kind == Kind::header && incoming.bytes.size() != n)
            throw std::runtime_error("unverified_scoped_shader");
        // A register packet may bind a shader through its own relocated
        // SH section, in either observation order. Coalesce only identical,
        // fully covered SH pairs. No other partial aliases are allowed.
        for (size_t i = staged.size(); i-- > 0;) {
            const auto& prior = staged[i];
            if (prior.address == at && prior.bytes.size() == n) {
                if (kinds[i] == kind) return prior.bytes;
                // Shared standalone tables retain their non-SH role, so a
                // later shader binding cannot absorb them into its header.
                if ((kind == Kind::sh_table && kinds[i] == Kind::table) ||
                    (kind == Kind::table && kinds[i] == Kind::sh_table)) {
                    kinds[i] = Kind::table;
                    return prior.bytes;
                }
            }
            if (kind == Kind::header && kinds[i] == Kind::sh_table &&
                scoped_shader_table(incoming, prior.address, prior.bytes.size())) {
                if (std::memcmp(incoming.bytes.data() + (prior.address - at), prior.bytes.data(), prior.bytes.size()))
                    throw std::runtime_error("invalid_scoped_shader_table");
                if (pack) remaining_payload += prior.bytes.size();
                staged.erase(staged.begin() + i);
                ranges.erase(ranges.begin() + i);
                kinds.erase(kinds.begin() + i);
            } else if (kind == Kind::sh_table && kinds[i] == Kind::header && scoped_shader_table(prior, at, n)) {
                const auto part = std::span(prior.bytes).subspan(at - prior.address, n);
                incoming.bytes.resize(n);
                if (engine.memory().read(at, incoming.bytes) != cpu::CopyResult::ok ||
                    !std::ranges::equal(part, incoming.bytes))
                    throw std::runtime_error("invalid_scoped_shader_table");
                return part;
            } else if (pack && (at < prior.address ? prior.address - at < n
                                                   : at - prior.address < prior.bytes.size())) {
                throw gpu::Error{"overlapping_submission_buffers", 0, at, n, "resource"};
            }
        }
        ranges.push_back({at, n});
        // Bound temporary work separately from the serialized slot count.
        // Validate the command exclusion and individual extent before reading.
        if (pack) {
            constexpr size_t max_staged_ranges = 4096;
            if (ranges.size() > max_staged_ranges) throw std::runtime_error("scoped_capture_work_limit");
            if (n > remaining_payload) throw gpu::Error{"submission_too_large", 0, at, n};
            remaining_payload -= n;
        }
        const auto pending = std::span(ranges);
        gpu::validate_ranges({capture.commands.address, root.size_bytes()}, {}, {},
                             pack ? pending.last(1) : pending);
        if (kind != Kind::header) {
            incoming.bytes.resize(n);
            if (engine.memory().read(at, incoming.bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("unreadable_scoped_resource");
        }
        kinds.push_back(kind);
        staged.push_back(std::move(incoming));
        return staged.back().bytes;
    };
    size_t remaining = gpu::max_submission_bytes / 4;
    auto words = [&](uint64_t at, size_t count, Kind kind) {
        if (count > remaining) throw std::runtime_error("scoped_capture_work_limit");
        remaining -= count;
        const auto& bytes = snapshot(at, count * 4, kind);
        std::vector<uint32_t> result(count);
        std::memcpy(result.data(), bytes.data(), bytes.size());
        return result;
    };
    // The guest is paused. Repeated bindings can share a proof for this scan only.
    std::map<Shader::ProgramPair, std::array<uint32_t, scoped_extra_words>> verified;
    const std::array<uint32_t, scoped_extra_words>* kernel = nullptr;
    std::array<uint32_t, 16> user{};
    std::array<bool, 16> present{};
    std::array<uint32_t, 3> threads{};
    uint32_t resource2{};
    std::vector<ScopedDispatchState> states;
    auto write_sh = [&](uint32_t reg, uint32_t value) {
        if (probe) probe->observe(reg, value);
        if (reg == 0x213) resource2 = value;
        if (reg >= 0x207 && reg <= 0x209) threads[reg - 0x207] = value;
        if (reg >= 0x240 && reg < 0x240 + user.size()) {
            user[reg - 0x240] = value;
            present[reg - 0x240] = true;
        }
    };
    bool graphics_bound = false;
    auto bind = [&](Shader::ProgramPair pair) {
        if (pair[0] != 0x20c) graphics_bound = true;
        if (probe) {
            if (pair[0] != 0x20c) throw std::runtime_error("non_compute_probe");
            probe->pair = pair;
        }
        if (auto it = verified.find(pair); it != verified.end()) {
            if (pair[0] == 0x20c) kernel = &it->second;
            return;
        }
        if (verified.size() >= gpu::max_submission_resources)
            throw std::runtime_error("scoped_capture_work_limit");
        std::vector<uint8_t> header;
        const auto program = shaders.verified_program(engine.memory(), pair, owned,
                                                      probe ? &probe->failure : nullptr, &header);
        if (!program || (probe && program->record.type != 0)) throw std::runtime_error("unverified_scoped_shader");
        snapshot(program->record.header, program->sizes.header, Kind::header, std::move(header));
        const auto& bytes = snapshot(program->record.code, program->sizes.code, Kind::code);
        auto& prefix = verified[pair];
        if (pair[0] == 0x20c) {
            const auto offset = ((uint64_t(pair[3] & 255) << 40) | (uint64_t(pair[1]) << 8))
                                - program->record.code;
            if (offset < bytes.size())
                std::memcpy(prefix.data(), bytes.data() + offset, std::min<size_t>(bytes.size() - offset, sizeof(prefix)));
            kernel = &prefix;
        }
    };
    auto scan = [&](auto&& self, Words stream, bool child) -> void {
        while (!stream.empty()) {
            if (probe) probe->offset = size_t(stream.data() - root.data());
            const auto h = stream[0];
            if (h == 0xffff1000u || (h >> 30) == 2) {
                stream = stream.subspan(1);
                continue;
            }
            const auto size = ((h >> 16) & 0x3fffu) + 2;
            if (h >> 30 != 3 || size > stream.size())
                throw std::runtime_error("invalid_scoped_packet");
            const auto op = (h >> 8) & 255;
            if (probe && op != 0x15 && op != 0x63 && op != 0x76) {
                if (op != 0x46 && op != 0x42 && op != 0x58 && op != 0x49 && op != 0x79 &&
                    op != 0x3c && op != 0x10)
                    throw std::runtime_error("unsupported_compute_probe_prefix");
                stream = stream.subspan(size);
                continue;
            }
            if (op == 0x10 && ((h >> 2) & 0x3f) == 9) {
                graphics_bound = false;
                kernel = nullptr;
                present.fill(false);
                threads.fill(0);
                resource2 = 0;
            }
            if ((op == 0x24 || op == 0x25 || op == 0x27 || op == 0x2c || op == 0x2d ||
                 op == 0x35 || op == 0x38) && !graphics_bound)
                throw std::runtime_error("unverified_scoped_draw");
            if ((op == 0x15 || op == 0x16) && (!kernel || (probe && h != 0xc0031500)))
                throw std::runtime_error("unverified_scoped_dispatch");
            if (op == 0x20 && !child && stream.size() >= 12) {
                const auto jump = scoped_predicated_jump(stream.first(12));
                snapshot(jump.predicate, 8, Kind::predicate);
                auto body = words(jump.child, jump.count, Kind::child);
                validate_scoped_jump_child(body);
                self(self, body, true);
                // A conditional child cannot establish a later binding.
                graphics_bound = false;
                kernel = nullptr;
                present.fill(false);
                threads.fill(0);
                resource2 = 0;
                stream = stream.subspan(12);
                continue;
            }
            if (op == 0x20 || op == 0x3f || op == 0x33)
                throw std::runtime_error("unsupported_scoped_jump");
            const auto p = stream.first(size);
            stream = stream.subspan(size);
            if (op == 0x15) {
                // These snapshots may feed execution only if no write aliases them.
                if (!child && dispatches) {
                    if (states.size() >= gpu::max_submission_resources)
                        throw std::runtime_error("scoped_capture_work_limit");
                    states.push_back({size_t(p.data() - root.data()), *kernel, user, present, threads, resource2});
                }
                if (probe) return;
                using K = ScopedExtraKernel;
                const auto extra = decode_scoped_extra(*kernel);
                const bool rgba = decode_scoped_image_store(*kernel);
                if (rgba || extra != K::unknown) {
                    const size_t first = extra == K::volume ? 12 : extra == K::image_x || rgba ? 8 : 4;
                    for (size_t i = first; i < first + 4; ++i)
                        if (!present[i]) throw std::runtime_error("missing_compute_user_data");
                    const auto input = rgba ? scoped_image_store_input(*kernel, user)
                                            : scoped_extra_input(*kernel, user);
                    if (!input) throw std::runtime_error("invalid_compute_input");
                    if (extra != K::volume) {
                        snapshot(input->address, input->bytes, Kind::constant);
                    } else {
                        const auto limit = words(input->address, 4, Kind::constant);
                        if (limit[0] && limit[1] && limit[2]) {
                            if (threads != std::array<uint32_t, 3>{8, 8, 1} ||
                                h != 0xc0031500 || p[4] != 0x41 || !p[1] || !p[2] ||
                                (limit[0] + 7ull) / 8 != p[1] || (limit[1] + 7ull) / 8 != p[2] ||
                                limit[2] != p[3])
                                throw std::runtime_error("invalid_scoped_volume_grid");
                            for (size_t i = 8; i < 12; ++i)
                                if (!present[i]) throw std::runtime_error("missing_compute_user_data");
                            const auto strides = words(input->address - 32, 3, Kind::constant);
                            snapshot(input->address - 16, 16, Kind::constant);
                            const auto data = scoped_volume_bytes(Words(user).subspan(8, 4),
                                                                  strides, Words(limit).first(3));
                            snapshot(data.address, data.bytes, Kind::constant);
                        }
                    }
                }
            }
            if (op == 0x76) {
                if (size < 3 || p[1] >= 0x400 || size - 2 > 0x400 - p[1])
                    throw std::runtime_error("invalid_scoped_shader_range");
                for (size_t i = 2; i < size; ++i) write_sh(p[1] + i - 2, p[i]);
                for (auto reg : Shader::program_registers) {
                    if (!reg || reg + 1 < p[1] || reg >= p[1] + size - 2) continue;
                    if (reg < p[1] || reg + 1 >= p[1] + size - 2)
                        throw std::runtime_error("invalid_scoped_shader_pair");
                    const size_t i = 2 + reg - p[1];
                    bind({reg, p[i], reg + 1, p[i + 1]});
                }
                continue;
            }
            if (op != 0x9f && op != 0x63 && op != 0x64) continue;
            if (size != 5 || (h & 255) || p[3] != 0x80000000 || !p[4] || p[4] > 0x3fff)
                throw std::runtime_error("invalid_scoped_table");
            const auto table = p[1] | (uint64_t(p[2]) << 32);
            if (probe) probe->table = {table, 8u * p[4]};
            const auto pairs = words(table, 2 * p[4], op == 0x63 ? Kind::sh_table : Kind::table);
            if (op != 0x63) continue;
            // Binding may reject the first pair. Preserve later compute
            // dimensions from the same checked table for the failure report.
            if (probe)
                for (size_t i = 0; i < pairs.size(); i += 2) probe->observe(pairs[i], pairs[i + 1]);
            for (size_t i = 0; i < pairs.size(); i += 2) {
                const auto reg = pairs[i];
                write_sh(reg, pairs[i + 1]);
                if (reg > 1 && std::ranges::count(Shader::program_registers, reg - 1))
                    throw std::runtime_error("invalid_scoped_shader_pair");
                if (!reg || !std::ranges::count(Shader::program_registers, reg)) continue;
                if (pairs.size() - i < 4 || pairs[i + 2] != reg + 1)
                    throw std::runtime_error("invalid_scoped_shader_pair");
                bind({reg, pairs[i + 1], reg + 1, pairs[i + 3]});
                i += 2;
            }
        }
    };
    scan(scan, root, false);
    if (pack) {
        // Keep the original table identities until every binding (including
        // a later relocated header) has been proved. Concatenate the bytes
        // already read, never reread a wider or gapped guest allocation.
        std::map<uint64_t, size_t> tables;
        std::vector<gpu::Resource> packed;
        for (size_t i = 0; i < staged.size(); ++i) {
            if (kinds[i] == Kind::table || kinds[i] == Kind::sh_table)
                tables.emplace(staged[i].address, i);
            else packed.push_back(std::move(staged[i]));
        }
        std::optional<Kind> previous;
        for (const auto& [address, i] : tables) {
            if (previous == kinds[i] && address - packed.back().address == packed.back().bytes.size()) {
                auto& bytes = packed.back().bytes;
                bytes.insert(bytes.end(), staged[i].bytes.begin(), staged[i].bytes.end());
            } else packed.push_back(std::move(staged[i]));
            previous = kinds[i];
        }
        staged.swap(packed);
    }
    // Probes inspect a diagnostic prefix. For a submission, verify the
    // command snapshot again after the last resource read and before either
    // output is committed. Each staged extent passed validate_ranges above.
    if (!probe) {
        if (generation != mappings.generation() ||
            !mappings.gpu_readable(engine, capture.commands.address, root.size_bytes()))
            throw std::runtime_error("unowned_dcb_range");
        capture.resources.swap(staged);
        try {
            validate_agc_submission(engine, capture, descriptor);
        } catch (...) {
            capture.resources.swap(staged);
            throw;
        }
    } else capture.resources.swap(staged);
    if (dispatches) dispatches->swap(states);
}
}
