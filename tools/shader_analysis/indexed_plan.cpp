// Cross-check captured registers against exact relocated programs. No
// execution, descriptor binding or presentation is implied.
#include "offline_commands.hpp"
#include "indexed_images.hpp"
#include <set>
#include <string>
#include <string_view>

namespace shader_steps {
namespace {
using namespace ps5;
using namespace ps5::runtime::live_profile;

// Only inspect a straight display stream. Independent passes
// and conditional execution need their own memory and control proofs.
using Entries = std::map<size_t,std::array<gpu::Address,2>>;
std::string program_pairs(const gpu::SubmissionCapture& capture, const ScopedIndexedPlan& plan,
                          Entries* entries = nullptr) try {
    if (plan.draws.empty() || plan.pre_wait_count || plan.offscreen_draw || plan.draws.size() > 128) return {};
    // Pixel resource inspection needs separate proof of its input bindings.
    if (entries && !plan.dispatches.empty()) return {};
    const auto& commands = capture.commands;
    std::vector<gpu::Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const OfflineCommands input(commands, memory);
    const auto packets = gpu::inspect(input.body);

    // Reject possible scratch or release aliases even if the recorded
    // values happen to agree. A write can span up to eight bytes.
    std::set<gpu::Address> writes;
    for (const auto& e : plan.effects)
        if (e.offset < plan.draws.back() &&
            (e.kind == SyncStep::release || e.kind == SyncStep::dma || e.kind == SyncStep::write_data))
            writes.insert(e.address);
    auto stable = [&](gpu::Address start, size_t size) {
        const auto it = writes.lower_bound(start > 7 ? start - 7 : 0);
        return it == writes.end() || (*it >= start && *it - start >= size);
    };
    if (!plan.dispatches.empty()) indexed_images::verify(capture, plan, packets, input, stable);
    auto index = [&](const gpu::Resource& resource) {
        if (!stable(resource.address, resource.bytes.size())) throw std::runtime_error("aliased program");
        return std::to_string(&resource - capture.resources.data());
    };
    indexed_detail::Bank sh;
    std::string result;
    size_t next = 0;
    for (const auto& p : packets) {
        if (p.opcode == 0x20 || p.opcode == 0x3f) return {};
        if ((p.opcode == 0x63 || (!plan.dispatches.empty() && (p.opcode == 0x64 || p.opcode == 0x9f))) &&
            !stable(p.address, p.pairs.size() * sizeof(gpu::Word))) return {};
        if (p.opcode == 0x63) {
            for (size_t j = 0; j < p.pairs.size(); j += 2) {
                if (p.pairs[j] >= 0x400) return {};
                sh[p.pairs[j]] = p.pairs[j+1];
            }
        } else if (p.opcode == 0x76) {
            for (size_t j = 1; j < p.payload.size(); ++j) sh[p.payload[0]+j-1] = p.payload[j];
        }
        const auto at = input.start + p.offset;
        if (at != plan.draws[next]) continue;
        if (p.opcode != 0x27 && p.opcode != 0x35) return {};
        for (const bool primitive : {true, false}) {
            const auto program = indexed_detail::program(capture, sh, primitive, at);
            if (program.entry != program.code.address) return {};
            if (entries) (*entries)[at][primitive ? 0 : 1] = program.entry;
            result += "\t" + index(program.header) + "\t" + index(program.code);
        }
        if (++next == plan.draws.size()) return result;
    }
    return {};
} catch (const gpu::Error&) {
    return {};
} catch (const std::runtime_error&) {
    return {};
}
}

// Only publish entries after the entire ordered pass has been checked,
// including the full header register pair and writes aliasing code or SH.
Entries draw_entries(const ps5::gpu::SubmissionCapture& capture) try {
    Entries entries;
    const auto plan = ps5::runtime::live_profile::plan_scoped_indexed(capture);
    if (program_pairs(capture,plan,&entries).empty()) return {};
    return entries;
} catch (const ps5::gpu::Error&) {
    return {};
} catch (const std::runtime_error&) {
    return {};
}

std::string indexed_plan(const ps5::gpu::SubmissionCapture& capture) {
    using namespace ps5;
    if (capture.origin != gpu::Origin::live || capture.queue_id != 1) return {};
    const auto& words = capture.commands.words;
    bool indexed_draw = false;
    for (size_t at = 0; at < words.size();) {
        const auto header = words[at];
        // An independent indexed pass can reach a flip without a wait.
        // Ask the same planner where it fails, without inventing a wait.
        const bool wait = header == 0xc0021018u;
        if (wait || (indexed_draw && header == 0xc004105cu && words.size() - at >= 6 &&
                     words[at + 2] != UINT32_MAX)) {
            try {
                const auto plan = runtime::live_profile::plan_scoped_indexed(capture);
                if (!wait || plan.render_wait != at || plan.draws.empty()) return "unplanned";
                auto result = "indexed\t" + std::to_string(at) + "\t" + std::to_string(plan.effects.size());
                for (const auto draw : plan.draws) result += "\t" + std::to_string(draw);
                const auto pairs = program_pairs(capture, plan);
                if (!pairs.empty()) result += "\npairs" + pairs;
                return result;
            } catch (const gpu::Error& error) {
                if (error.stage && std::string_view(error.stage) == "packet")
                    return "unplanned\t" + std::to_string(error.offset);
                return "unplanned";
            } catch (const std::runtime_error&) {
                return "unplanned";
            }
        }
        const size_t length = 2 + ((header >> 16) & 0x3fff);
        if ((header >> 30) != 3 || length > words.size() - at) return {};
        indexed_draw |= header == 0xc0042700u || header == 0xc0033500u;
        at += length;
    }
    return {};
}
}
