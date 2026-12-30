#pragma once
#include "runtime/agc_release.hpp"
#include "runtime/agc_submit.hpp"
#include "services/counter.hpp"
#include "services/extra_driver.hpp"
#include <algorithm>
#include <vector>

namespace ps5::runtime {
// Valid only while the same guest session is paused. A boundary-only
// inspection discards the validated writes without advancing the counter.
struct AuxiliarySubmission {
    uint32_t queue{};
    bool notify{};
    std::vector<release::ReleaseWrite> writes;
    size_t count{}, words{}, releases{};

    uint64_t publish(cpu::Engine& engine, services::Counter& counter, auto&& interrupt) {
        for (auto& write : writes)
            if (write.timestamp) write.value = counter.read();
        release::publish_releases(writes, [&](uint64_t address, const auto& data) {
            return engine.memory().write(address, data);
        });
        if (notify) interrupt(queue);
        return 0;
    }
};

// AnyPS5 7251c7a8 libSceAgcDriver/Submit/src/{Acb,Dcb}.cpp. Both session
// mapping owners check the view and current engine permissions. Auxiliary
// queues retire synchronously while the guest is paused. The frame path
// retains ownership of SubmitDcb, including draws and dispatches.
inline AuxiliarySubmission prepare_auxiliary(std::string_view nid, cpu::Engine& engine,
                                             const auto& mappings, const cpu::Registers& args) {
    const bool compute = nid == services::submit_acb || nid == services::submit_multi_acbs;
    const bool multi = nid != services::submit_acb && nid != services::submit_agr;
    if (!std::ranges::count(services::auxiliary_submit_nids, nid))
        throw std::runtime_error("unsupported_auxiliary_submit");
    const auto queue = compute ? uint32_t(args.rdi) : 0u;
    if (compute && (queue < services::compute_queue_begin || queue >= services::compute_queue_end))
        throw std::runtime_error("invalid_acb_queue");
    const auto first = compute ? args.rsi : args.rdi;
    const auto sizes = compute ? args.rdx : args.rsi;
    const auto count = multi ? uint32_t(compute ? args.rcx : args.rdx) : 1u;
    AuxiliarySubmission plan;
    plan.queue = queue;
    plan.count = count;
    if (!count) return plan;
    if (count > gpu::max_submission_resources) throw std::runtime_error("invalid_submit_count");
    engine.finish_gpu_writes();
    auto& memory = engine.memory();
    std::vector<gpu::BufferRange> commands;
    std::vector<gpu::BufferRange> inputs;
    if (!multi) {
        auto packet = args;
        packet.rdi = first;
        try {
            commands.push_back(read_submit_dcb(engine, args.rip, packet).commands);
        } catch (const gpu::Error& error) {
            throw std::runtime_error(error.reason);
        }
        inputs.push_back({first, 16});
    } else {
        auto read = [&]<typename T>(uint64_t at, std::vector<T>& data) {
            const auto bytes = data.size() * sizeof(T);
            if (!at || at % alignof(T) || at > UINT64_MAX - bytes ||
                memory.read(at, {reinterpret_cast<uint8_t*>(data.data()), bytes}) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_submit_array");
            inputs.push_back({at, bytes});
        };
        std::vector<uint64_t> addresses(count);
        std::vector<uint32_t> lengths(count);
        read(first, addresses);
        read(sizes, lengths);
        for (size_t i = 0; i < count; ++i)
            commands.push_back({addresses[i], sizeof(uint32_t) * lengths[i]});
    }
    for (auto [at, bytes] : commands) {
        if (at % 4 || bytes / 4 > gpu::max_submission_words - plan.words || !mappings.gpu_readable(engine, at, bytes))
            throw std::runtime_error("invalid_submit_range");
        plan.words += bytes / 4;
        inputs.push_back({at, bytes});
    }

    // Validate the entire batch, including later targets, before publishing
    // any writes. Preserve repeated targets and reject self-modifying streams.
    auto stage = [&](uint64_t address, uint64_t value, bool timestamp, size_t alignment) {
        release::ReleaseWrite write{address, value, {}, timestamp};
        if (address % alignment || !mappings.gpu_writable(engine, address, 8) ||
            std::ranges::any_of(inputs, [&](auto input) {
                return address >= input.address ? address - input.address < input.bytes : input.address - address < 8;
            }) || memory.read(address, write.before) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_submit_target");
        plan.writes.push_back(write);
    };
    for (auto [at, bytes] : commands) {
        std::vector<uint32_t> words(bytes / 4);
        if (memory.read(at, {reinterpret_cast<uint8_t*>(words.data()), bytes}) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_submit_commands");
        for (std::span<const uint32_t> p{words}; !p.empty();) {
            const size_t n = p[0] == 0xffff1000 ? 1 : 2 + ((p[0] >> 16) & 0x3fff);
            if (n > p.size()) throw std::runtime_error("truncated_submit_packet");
            auto pair = [&](size_t i) { return p[i] | (uint64_t(p[i+1]) << 32); };
            const auto opcode = p[0] & 0xc000ffffu;
            if (opcode == 0xc0003700 && n >= 8 && !(n % 4) && p[1] == 0x100200) {
                const auto address = pair(2);
                if (!mappings.owns_virtual(address, (n - 4) * 4)) throw std::runtime_error("invalid_submit_target");
                for (size_t i = 4; i < n; i += 2) stage(address + (i - 4) * 4, pair(i), false, 4);
            } else if (p[0] == 0xc0064900) {
                const bool eop = p[2] == 0x42000000u && (p[1] & ~0x06000000u) == 0x528 &&
                                 !p[7] && pair(3) && n == p.size();
                if (!eop && !release::inline_release(p.data())) throw std::runtime_error("unsupported_submit_release");
                if (pair(3)) {
                    stage(pair(3), pair(5), p[2] == 0x60000000u, 8);
                    ++plan.releases;
                }
                plan.notify |= eop;
            } else if (opcode != 0xc0001000) {
                throw std::runtime_error("unsupported_submit_packet");
            }
            p = p.subspan(n);
        }
    }
    return plan;
}

inline uint64_t submit_auxiliary(std::string_view nid, cpu::Engine& engine,
                                 const auto& mappings, services::Counter& counter,
                                 const cpu::Registers& args, auto&& interrupt) {
    return prepare_auxiliary(nid, engine, mappings, args).publish(engine, counter, interrupt);
}
}
