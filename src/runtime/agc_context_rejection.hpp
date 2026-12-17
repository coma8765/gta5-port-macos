#pragma once
#include "runtime/generated_startup.hpp"

#include <algorithm>
#include <bit>
#include <string>

namespace ps5::runtime {
inline void each_registered_pass(const MainCall& main, auto&& compare) {
    for (const auto* pass : {&main.post_pass, &main.stream_pass, &main.restored_pass, &main.following_pass,
            &main.later_lines, &main.later_restore, &main.repeated_lines, &main.sampler_pass,
            &main.compute_lines, &main.compute_restore, &main.repeated_triangles, &main.input_restore,
            &main.after_stream, &main.stream_restore, &main.next_state, &main.pixel_restore, &main.pixel_follow,
            &main.after_six, &main.after_tiles, &main.after_sample, &main.after_clear}) compare(*pass);
    for (const auto& pass : main.third_draw_passes) compare(pass);
    for (const auto& pass : main.surface_passes) compare(pass);
}

// Metadata comparison only. Never use the rejected selector to form a slot
// address. An identity here describes a registered state, not a caller.
inline std::string unsupported_selection(const MainCall& main, uint32_t selector, uint64_t state) {
    std::string label = "_unsupported_selector";
    // Highest index in PostDrawContext::supports_selector.
    if (selector > 0x32) return label;
    label += "_index_" + std::to_string(selector);
    auto compare = [&](const NestedContext& context, const NestedSurface& surface, const char* family) {
        if (!context.sp || !context.resume || !context.state || context.selector != selector ||
            !surface.storage) return;
        label += family;
        label += surface.storage == main.nested_surface.storage && context.state == state ? "_identity" : "_selector_only";
    };
    compare(main.nested_context, main.nested_surface, "_nested");
    compare(main.direct_context, main.direct_surface, "_direct");
    compare(main.sampled_context, main.sampled_surface, "_sampled");
    compare(main.post_clear_context, main.post_clear_surface, "_post_clear");
    compare(main.static_context, main.after_static, "_static");
    compare(main.inputs_context, main.after_inputs, "_inputs");
    // Initial surface registrations carry return sites only. Their state
    // pointer would require an additional guest read.
    if (selector == 0x26 && std::ranges::any_of(main.surface_passes, [](const auto& pass) {
            return pass.state_return && pass.surface_return;
        })) label += "_initial_surface_selector_only";
    return label;
}

// Called only after the active restore failed its full predicate. An
// identity in another pass does not authorize moving it to this frame.
inline std::string stream_context_rejection(const MainCall& main, uint64_t sp, uint64_t dcb,
                                            uint64_t state, auto&& word) try {
    const auto& restore = main.stream_restore;
    const auto& post = restore.context;
    const auto owner = main.nested_surface.storage;
    if (!sp || sp != post.sp || sp > UINT64_MAX - 0x228 || !owner || !main.context_return ||
        !dcb || !post.wrapper.resume || !post.resume || restore.state_return != post.resume)
        return "invalid_post_draw_state_profile";

    const auto selector = uint32_t(word(sp + 0xd4));
    const bool selection = selector == post.selector && state == post.state && post.selected(owner, word);
    const bool wrapper = post.wrapper_matches(owner, word);
    std::string reason = "invalid_post_draw_state_";
    if (!selection && !wrapper) reason += "selection_and_wrapper_changed";
    else if (!selection) reason += "selection_changed";
    else if (!wrapper) reason += "wrapper_changed";
    else reason += "temporary_changed";

    bool identity = false;
    unsigned matches = 0;
    auto compare = [&](const MainCall::SurfacePass& pass) {
        const auto& candidate = pass.context;
        if (!candidate.sp || !candidate.resume || pass.state_return != candidate.resume ||
            candidate.state != state || candidate.selector != selector || !candidate.selected(owner, word)) return;
        identity = true;
        if (candidate.matches(sp, main.context_return, owner, dcb, word)) ++matches;
    };
    each_registered_pass(main, compare);
    // Classify the observed selector only. A known selector says nothing
    // about whether its owner slot or the corresponding record is valid.
    if (!selection && wrapper && !identity) {
        reason += "_registered_none";
        if (!PostDrawContext::supports_selector(selector)) return reason + unsupported_selection(main, selector, state);
        if (selector != post.selector) return reason + "_known_selector_changed";
        if (state != post.state) return reason + "_same_selector_state_changed";
        return reason + "_same_selector_slot_unverified";
    }
    return reason + (matches > 1 ? "_registered_ambiguous" : matches == 1 ? "_registered_full" :
                     identity ? "_registered_identity_only" : "_registered_none");
} catch (...) {
    return "invalid_post_draw_state_unavailable";
}

// Compare only complete, unmodified registered frames. A matching return
// or selector on its own never establishes an alternate parent.
inline std::string stream_parent_rejection(const MainCall& main, uint64_t sp, uint64_t dcb,
                                           auto&& word) try {
    const auto& post = main.stream_restore.context;
    const auto owner = main.nested_surface.storage;
    std::string reason = "invalid_stream_context_parent";
    if (!post.wrapper_matches(owner, word)) reason += "_foreign_wrapper";
    if (word(sp + 0xb8) != sp + 0xe8) reason += "_helper_link";
    if (word(sp + 0xe8) != sp + 0x138) reason += "_wrapper_link";
    if (word(sp + 0xf0) != post.resume) reason += "_state_return";

    unsigned full = 0;
    each_registered_pass(main, [&](const MainCall::SurfacePass& pass) {
        const auto& candidate = pass.context;
        if (candidate.sp == sp && pass.state_return == candidate.resume &&
            candidate.matches(sp, main.context_return, owner, dcb, word)) ++full;
    });
    const auto post_draw = full;
    auto nested = [&](const NestedContext& context, const NestedSurface& surface) {
        if (context.sp == sp && surface.storage == owner && context.matches(sp, surface, dcb, word)) ++full;
    };
    nested(main.nested_context, main.nested_surface);
    nested(main.direct_context, main.direct_surface);
    nested(main.sampled_context, main.sampled_surface);
    nested(main.post_clear_context, main.post_clear_surface);
    nested(main.static_context, main.after_static);
    nested(main.inputs_context, main.after_inputs);
    return reason + (full > 1 ? "_registered_ambiguous" : post_draw ? "_registered_post_draw" :
                     full ? "_registered_nested" : "_registered_none");
} catch (...) {
    return "invalid_stream_context_parent_unavailable";
}

// Use the same direct CALL form as service_call. Only the verified helper
// may be reached from a different return site in the main image.
inline std::optional<uint64_t> direct_call_return_target(const DtInit& init, uint64_t pc, auto&& read) {
    if (pc < init.text_begin || pc >= init.text_end || pc - init.text_begin < 5) return {};
    std::array<uint8_t, 5> call{};
    read(pc - call.size(), call);
    if (call[0] != 0xe8) return {};
    const int64_t delta = std::bit_cast<int32_t>(std::array{call[1], call[2], call[3], call[4]});
    if (delta < 0 ? uint64_t(-delta) > pc - init.text_begin : uint64_t(delta) >= init.text_end - pc)
        return {};
    return pc + delta;
}

inline bool same_context_helper(const DtInit& init, uint64_t prior, uint64_t current, auto&& read) try {
    const auto expected = direct_call_return_target(init, prior, read);
    return expected && direct_call_return_target(init, current, read) == expected;
} catch (...) {
    return false;
}

struct StreamCxParent {
    uint64_t resume{}, compute_state{};
};

// Only for a CX request following a verified topology group or dispatch.
// The former helper's saved DCB overlaps the topology return. The phase
// checks the live command buffer, both cursors and all three lists instead.
inline StreamCxParent require_stream_context(const MainCall& main, const DtInit& init, uint64_t sp,
                                             uint64_t dcb, uint64_t state, auto&& word, auto&& read,
                                             uint64_t prior_compute_data = 0) {
    const auto& pass = main.stream_restore;
    const auto& post = pass.context;
    const auto owner = main.nested_surface.storage;
    if (!sp || sp != post.sp || sp > UINT64_MAX - 0x228 || !dcb || !owner ||
        !post.resume || post.resume != pass.state_return || !main.context_return)
        throw std::runtime_error("invalid_stream_context_profile");
    if (word(sp + 0xd8) != owner) throw std::runtime_error("invalid_stream_context_owner");
    // The restore completed before this CX operation. Its return belongs to
    // history. The current parent must share the registered caller's image.
    const auto parent = word(sp + 0xf0);
    auto in_text = [&](uint64_t pc) { return pc && pc >= init.text_begin && pc < init.text_end; };
    if (word(sp + 0xb8) != sp + 0xe8 || word(sp + 0xe8) != sp + 0x138 ||
        !in_text(main.context_return) || !in_text(post.wrapper.resume) || !in_text(parent))
        throw std::runtime_error(stream_parent_rejection(main, sp, dcb, word));
    const auto selector = uint32_t(word(sp + 0xd4));
    const bool compute = prior_compute_data && selector == 7;
    // Slot seven is local to the immediate post-dispatch pair. Require
    // both the original published record and the newly selected slot.
    const bool selected = compute
        ? post.compute_selected(owner, state, word) && post.selected(owner, word) &&
          word(post.state + 8) == prior_compute_data
        : state == post.state && selector == post.selector && post.selected(owner, word);
    if (!selected || !post.wrapper_matches(owner, word))
        throw std::runtime_error(stream_context_rejection(main, sp, dcb, state, word));
    // A complete competing post-draw owner is never a stream continuation.
    // Nested owners already require a different second link.
    each_registered_pass(main, [&](const MainCall::SurfacePass& other) {
        if (&other != &pass && other.context.sp == sp && other.state_return == parent &&
            other.context.resume == parent && other.context.matches(sp, main.context_return, owner, dcb, word))
            throw std::runtime_error(stream_parent_rejection(main, sp, dcb, word));
    });
    if (parent != post.resume && !same_context_helper(init, post.resume, parent, read))
        throw std::runtime_error("invalid_stream_context_helper");
    return {parent, compute ? state : 0};
}

}
