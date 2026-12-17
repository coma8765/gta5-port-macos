#pragma once
#include "runtime/agc_context_rejection.hpp"
#include "runtime/agc_post_pixel_sync.hpp"
#include "runtime/sampler_handoff_checks.hpp"

namespace ps5::runtime {
inline uint32_t sampler_owner_index(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(uint32_t)> bytes{};
    if (engine.memory().read(address, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_sampler_index");
    return std::bit_cast<uint32_t>(bytes);
}

struct IndexedSamplerBinding {
    uint64_t owner, slot, source;
    bool operator==(const IndexedSamplerBinding&) const = default;
};

inline std::optional<IndexedSamplerBinding> indexed_sampler_binding(const MainCall& main, uint64_t dcb,
                                                                    auto word, auto read_index) try {
    if (!main.post_pixel_surface_sync || !main.post_pixel_surface_sync->sampler_successor) return {};
    const auto& site = *main.post_pixel_surface_sync->sampler_successor;
    const auto frame = main.nested_surface.sp, owner = main.nested_surface.storage, bias = main.topology_bias;
    if (frame < 0x40 || frame > UINT64_MAX - 0x218 || !owner || owner > UINT64_MAX - 0x6e7 ||
        !bias || bias > UINT64_MAX - 0x2d766f4)
        return {};
    const auto target = bias + 0x2d766f4;
    if (word(frame + 0xa8) != frame + 0xd8 || word(frame + 0xb0) != bias + 0x35ca ||
        word(frame + 0xd8) != frame + 0x128 || word(frame + 0xe0) != site.resume ||
        word(frame + 0x128) != frame + 0x198 || word(frame + 0x130) != bias + 0x262d09 ||
        word(frame + 0x198) != frame + 0x218 || word(frame + 0x1a0) != bias + 0x263b32 ||
        word(frame + 0x118) != target || word(owner + 0x6e0) != target ||
        word(frame + 0x120) != owner || word(frame + 0x178) != owner || word(frame + 0x180) != owner ||
        word(frame + 0x50) != dcb || word(frame + 0x70) >> 32 != site.selector)
        return {};
    const auto source = word(frame + 0x58);
    if (!source || word(frame + 0x68) != source || word(frame + 0x98) != source ||
        word(frame + 0xc0) != source)
        return {};
    const auto slot = site.source_slot(owner, read_index);
    if (!slot || word(*slot) != source) return {};
    return IndexedSamplerBinding{owner, *slot, source};
} catch (...) {
    return {};
}

// Diagnostic only, at the existing bounded stop. No callback is selected for dispatch.
inline SamplerHandoffChecks compare_sampler_handoff(std::optional<PostPixelSurfaceSync::Completion>& pending,
        cpu::Engine& engine, const MainCall& main, const DtInit& init, const cpu::Exit& exit,
        CommandAllocation current, const RegisterList& active, const PublishedList& saved,
        std::stop_token cancel, auto word, auto read_text, auto read_index) {
    auto completion = std::exchange(pending, std::nullopt);
    SamplerHandoffChecks out;
    if (!completion || exit.reason != cpu::Reason::service) return out;
    if (cancel.stop_requested()) {
        out.completion = "cancelled";
        return out;
    }
    auto check = [](auto&& compare) -> const char* {
        try {
            const std::optional<bool> match = compare();
            return match ? (*match ? "match" : "mismatch") : "unreadable";
        } catch (...) {
            return "unreadable";
        }
    };
    std::optional<bool> retained;
    out.completion = check([&] { return retained = completion->matches(engine, current, active, saved); });
    if (retained != true) return out;

    const auto& args = exit.state;
    unsigned matches{};
    const PlatformCall* candidate{};
    out.key = check([&] {
        if (args.rdx || args.rsi != 16 || args.rdi != current.descriptor ||
            (args.rsp & 15) != 8 || args.rsp > UINT64_MAX - 7) return false;
        std::optional<uint64_t> ret;
        for (const auto& call : main.update_calls) {
            if (call.service != Service::event_write || call.sync_profile != stream_sequence(StreamStep::sample).profile ||
                call.trap_pc != exit.trap_pc || call.rsp != args.rsp || call.output != args.rdi || call.source != args.rsi)
                continue;
            if (!ret) ret = word(args.rsp);
            if (*ret == call.return_pc) {
                candidate = &call;
                ++matches;
            }
        }
        return matches == 1;
    });
    if (matches != 1) return out;
    bool frame_matches{};
    out.frame = check([&] { return frame_matches = candidate->callers && candidate->callers->matches(args, word); });
    if (!frame_matches) return out;

    const auto frame = main.nested_surface.sp;
    const auto owner = main.nested_surface.storage;
    const auto bias = main.topology_bias;
    if (frame < 0x40 || frame > UINT64_MAX - 0x218 || !owner || owner > UINT64_MAX - 0x6ef ||
        !bias || bias > UINT64_MAX - 0x2d76b44) return out;
    out.owner_relation = check([&] {
        const auto target = bias + 0x2d766f4;
        return word(owner + 0x6e0) == target && word(frame + 0x118) == target && word(frame + 0x120) == owner &&
               word(frame + 0x178) == owner && word(frame + 0x180) == owner &&
               stream_sampler_source(frame, bias, current.descriptor, owner, word);
    });
    out.outer_update_link = check([&] {
        return stream_sampler_link(frame, bias, word) && word(frame + 0x128) == frame + 0x198 &&
               word(frame + 0x130) == bias + 0x262d09 && word(frame + 0x198) == frame + 0x218 &&
               word(frame + 0x1a0) == bias + 0x263b32;
    });

    // Keep the aggregates above in their legacy short-circuit order. These
    // additional checks are independent so one failed comparison cannot hide another.
    auto& fields = out.fields;
    const auto target = bias + 0x2d766f4;
    const auto equal = [&](uint64_t at, uint64_t expected) {
        return check([&] { return word(at) == expected; });
    };
    const auto matches_field = [](std::string_view field) { return field == "match"; };
    fields.owner_identity = check([&] {
        return word(frame + 0x120) == owner && word(frame + 0x178) == owner && word(frame + 0x180) == owner;
    });
    fields.target_identity = check([&] {
        return word(owner + 0x6e0) == target && word(frame + 0x118) == target;
    });
    std::optional<uint64_t> source;
    fields.source_copies = check([&] {
        source = word(frame + 0x58);
        return *source && word(frame + 0x68) == *source && word(frame + 0x98) == *source &&
               word(frame + 0xc0) == *source;
    });
    if (source) fields.legacy_source_identity = check([&] { return *source == bias + 0x2d7663c; });
    if (matches_field(fields.source_copies) && matches_field(fields.owner_identity))
        fields.owner_source_relation = equal(owner + 0x6e8, *source);
    fields.dcb_copy = equal(frame + 0x50, current.descriptor);
    std::optional<uint64_t> selector;
    fields.legacy_selector = check([&] { return (selector = word(frame + 0x70) >> 32) == 6; });
    fields.selector_zero_candidate = selector ? (*selector == 0 ? "match" : "mismatch") : "unreadable";
    fields.packed_dcb_selector = equal(frame + 0xa0, current.descriptor | (6ull << 32));
    fields.bind_frame_link = equal(frame + 0xa8, frame + 0xd8);
    fields.bind_return = equal(frame + 0xb0, bias + 0x35ca);
    fields.sampler_frame_link = equal(frame + 0xd8, frame + 0x128);
    const auto registered_return = bias + stream_sequence(StreamStep::sample).profile;
    std::optional<uint64_t> sampler_return;
    fields.sampler_return = check([&] { return (sampler_return = word(frame + 0xe0)) == registered_return; });
    fields.update_frame_link = equal(frame + 0x128, frame + 0x198);
    fields.update_return = equal(frame + 0x130, bias + 0x262d09);
    fields.enclosing_frame_link = equal(frame + 0x198, frame + 0x218);
    fields.enclosing_return = equal(frame + 0x1a0, bias + 0x263b32);
    const bool links_match = matches_field(fields.bind_frame_link) && matches_field(fields.sampler_frame_link) &&
        matches_field(fields.update_frame_link) && matches_field(fields.enclosing_frame_link);
    if (sampler_return && links_match) {
        fields.sampler_helper_candidate = check([&]() -> std::optional<bool> {
            const auto registered = direct_call_return_target(init, registered_return, read_text);
            const auto observed = direct_call_return_target(init, *sampler_return, read_text);
            if (!registered || !observed) return false;
            return registered == observed;
        });
    }
    if (!main.post_pixel_surface_sync || !main.post_pixel_surface_sync->sampler_successor || !links_match ||
        !matches_field(fields.bind_return) || !matches_field(fields.update_return) ||
        !matches_field(fields.enclosing_return))
        return out;
    const auto& indexed = *main.post_pixel_surface_sync->sampler_successor;
    fields.indexed_edge = sampler_return ? (*sampler_return == indexed.resume ? "match" : "mismatch") : "unreadable";
    if (!matches_field(fields.indexed_edge)) return out;
    fields.indexed_selector = selector ? (*selector == indexed.selector ? "match" : "mismatch") : "unreadable";
    if (matches_field(fields.indexed_selector) && matches_field(fields.owner_identity) &&
        matches_field(fields.target_identity) && matches_field(fields.dcb_copy)) {
        fields.indexed_source = check([&]() -> std::optional<bool> {
            if (std::string_view(fields.source_copies) == "unreadable") return std::nullopt;
            if (!matches_field(fields.source_copies)) return false;
            const auto slot = indexed.source_slot(owner, read_index);
            return slot && word(*slot) == *source;
        });
    }
    return out;
}
}
