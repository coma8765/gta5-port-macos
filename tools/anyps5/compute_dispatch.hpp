#pragma once

#include "compute_calls.hpp"
#include "gpu/image_view.hpp"
#include "gpu/shader/program_sections.hpp"

namespace compute_dispatch {
using namespace ps5::gpu;

// Evidence for the scoped direct queue only. Keep the original packet and
// allocations, including padding, separate from AnyPS5's linked copy.
struct Write {
    Word pc, user;
    BufferRange range; // full descriptor extent, including padding
    Word stride; // bytes per buffer record or image row
    Word width, height; // zero for a buffer
};

struct Dispatch {
    SubmissionCapture packet;
    compute_calls::Request request;
    std::array<Word, 3> groups;
    Word wave;
    std::string digest;
    std::vector<compute_calls::Site> calls;
    std::vector<Word> linked;
    std::vector<Write> writes;
};

// Direct descriptors only. No inferred table loads, modified address
// registers, conditional stores or cross-workgroup write races.
inline void inspect_writes(Dispatch& d, const ShaderRecompiler::RdnaProgram& program,
                           std::span<const Snapshot> memory) {
    using enum ShaderRecompiler::RdnaOpcode;
    const auto& state = d.request.plan.dispatch;
    const auto user = std::span(state.user).first(d.request.users());
    const auto [x, y, z] = state.threads;
    bool ended = false, v2 = false, v3 = false;
    for (const auto& i : program.instructions) {
        const auto pc = i.programCounter;
        auto fail = [&](const char* reason) {
            throw std::runtime_error(std::string(reason) + " pc=" + std::to_string(pc));
        };
        if (ended) fail("trailing_compute_instruction");
        if (i.op == SEndpgm) {
            ended = true;
            continue;
        }
        if (!d.calls.empty()) {
            if (i.op == SSwappcB64 || i.op == SMovB32) continue;
            fail("unsupported_linked_compute_instruction");
        }
        const auto first = i.rawWords[0];
        // Immediate zero into v2/v3 leaves the local coordinates intact.
        if (i.op == VMovB32 && (first == 0x7e040280 || first == 0x7e060280)) {
            v2 |= first == 0x7e040280;
            v3 |= first == 0x7e060280;
            continue;
        }
        if (i.wordCount != 2 || (i.op != BufferStoreDword && i.op != ImageStore))
            fail("unsupported_compute_instruction");
        if (d.groups != std::array<Word,3>{1,1,1} || z != 1)
            fail("unproven_compute_write_grid");
        const Word second = i.rawWords[1];
        const Word reg = ((second >> 16) & 31) * 4;
        const size_t count = i.op == BufferStoreDword ? 4 : 8;
        if (reg + count > user.size()) fail("missing_compute_descriptor");
        const auto descriptor = user.subspan(reg, count);
        Write write{pc, reg, {}, 0, 0, 0};
        if (i.op == BufferStoreDword) {
            // DWORD v0, v0 idxen, SOFFSET=0.
            if (first != 0xe0702000 || (second & ~0x1f0000u) != 0x80000000 || y != 1)
                fail("unsupported_compute_buffer_store");
            const auto v = resolve_buffer(descriptor, memory, x);
            write.range = {v.address, v.bytes.size()};
            write.stride = v.stride;
        } else {
            // 2D RGBA, XY from v[0:1]. TIDIG_COMP_CNT must supply Y.
            if (!v2 || !v3 || first != 0xf0200f08 || (second & ~0x1f0000u) ||
                ((state.resource2 >> 11) & 3) != 1)
                fail("unsupported_compute_image_store");
            const auto v = resolve_image_load(descriptor, memory);
            if (x > v.width || y > v.height) fail("compute_image_bounds");
            write = {pc, reg, {v.address, v.bytes.size()}, v.row_bytes, v.width, v.height};
        }
        const auto overlaps = [&](Address address, size_t bytes) {
            return address < write.range.address + write.range.bytes &&
                   write.range.address < address + bytes;
        };
        for (const auto& other : d.writes)
            if (overlaps(other.range.address, other.range.bytes)) fail("conflicting_compute_views");
        for (const auto& step : d.request.plan.effects)
            if (step.address && overlaps(step.address, 8)) fail("aliased_compute_label");
        d.writes.push_back(write);
    }
    if (!ended) throw std::runtime_error("missing_compute_end");
}

// The sealed PS5C envelope contains only registrations. A PS5S capture
// with backing snapshots places them after the ordered registration pairs.
// Validate disjointness before separating the two sets.
inline Dispatch verify(SubmissionCapture packet, size_t registrations) {
    validate_submission(packet);
    if (!registrations || registrations > packet.resources.size() / 2)
        throw std::runtime_error("invalid_compute_registration_count");
    auto backing = std::move(packet.resources);
    packet.resources.assign(backing.begin(), backing.begin() + 2 * registrations);
    auto request = compute_calls::Request::verify(packet);
    packet.resources = std::move(backing);
    const auto offset = request.plan.dispatch.offset;
    const auto p = std::span(packet.commands.words).subspan(offset, 5);
    // Match pinned AnyPS5 Driver/Dispatch/Dispatch.cpp. Queue validation
    // currently admits only initiator 0x41 (wave64).
    const Word wave = (p[4] & 0x8000) ? 32 : 64;
    const std::array groups{p[1], p[2], p[3]};
    Dispatch d{std::move(packet), std::move(request), groups, wave, {}, {}, {}, {}};
    try {
        const auto& state = d.request.plan.dispatch;
        // ScopedComputeRequest has bounded the relocated SH table. Do
        // not combine contradictory registration and live launch state.
        using program_detail::read_field;
        const auto& header = d.packet.resources.front();
        const auto table = read_field(header, 32, 8) - header.address;
        for (size_t i = 0; i < header.bytes[92]; ++i) {
            const auto reg = read_field(header, table + 8 * i, 4);
            const auto value = read_field(header, table + 8 * i + 4, 4);
            if ((reg == 0x212 && value != state.resource1) ||
                (reg == 0x213 && value != state.resource2) ||
                (reg == 0x228 && value) ||
                (reg >= 0x207 && reg <= 0x209 && value != state.threads[reg - 0x207]))
                throw std::runtime_error("conflicting_compute_register");
        }
        if (((state.resource2 >> 11) & 3) == 3)
            throw std::runtime_error("invalid_compute_thread_components");
        if (state.resource2 & 1) throw std::runtime_error("unsupported_compute_scratch");
        uint64_t lanes = 1;
        for (size_t axis = 0; axis < 3; ++axis) {
            const auto n = uint64_t(groups[axis]) * state.threads[axis];
            if (n > UINT32_MAX / lanes) throw std::runtime_error("compute_grid_overflow");
            lanes *= n;
        }
        std::vector<Snapshot> memory;
        for (const auto& r : std::span(d.packet.resources).subspan(2 * registrations))
            memory.push_back({r.address, r.bytes});
        const auto& words = d.request.programs.at(d.request.caller());
        d.digest = compute_calls::identity(words);
        ShaderRecompiler::RdnaProgram caller;
        ShaderRecompiler::DecodeRdnaProgram(words, caller);
        compute_calls::Link link;
        try {
            link.translate(caller, d.request, wave, [](const auto&) {});
        } catch (const std::exception&) {
            if (link.missing) throw std::runtime_error(link.missing);
            throw;
        }
        if (link.missing) throw std::runtime_error(link.missing);
        d.calls = std::move(link.sites);
        d.linked = std::move(link.words);
        // The linker has already proved the return extent. Only inspect
        // instructions appended after the caller, in linked PC space.
        for (const auto& i : link.decoded.instructions) {
            using enum ShaderRecompiler::RdnaOpcode;
            if (i.programCounter <= caller.instructions.back().programCounter) continue;
            if (i.op != SMovB32 && i.op != SSetpcB64 && i.op != SCodeEnd)
                throw std::runtime_error("unsupported_compute_callee pc=" + std::to_string(i.programCounter));
        }
        inspect_writes(d, caller, memory);
        return d;
    } catch (const Error& e) {
        throw std::runtime_error("compute packet=" + std::to_string(offset) + " " + e.reason);
    } catch (const std::exception& e) {
        throw std::runtime_error("compute packet=" + std::to_string(offset) + " " + e.what());
    }
}

// PS5C v1 seals only code/header pairs. Verify the seal before extracting
// queue identity. A store needing uncaptured backing will fail closed.
inline Dispatch decode(std::span<const uint8_t> bytes) {
    using Request = compute_calls::Request;
    const auto registrations = Request::decode(bytes).programs.size();
    return verify(decode_submission(bytes.subspan(Request::prefix)), registrations);
}
}
