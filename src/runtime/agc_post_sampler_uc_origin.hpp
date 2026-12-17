#pragma once
#include "runtime/agc_post_sampler_uc.hpp"

namespace ps5::runtime {
// Capture the actual receiver at the stopped indirect CALL. Its member is
// read here only. Later writes cannot substitute a different producer.
struct PostSamplerUcPin {
    PostSamplerUc::Origin origin;
    uint64_t receiver, target;
    uint64_t producer_frame, intermediary_frame;

    static std::optional<PostSamplerUcPin> capture(const PostSamplerUcProfile& site, const cpu::Registers& args,
            CommandAllocation allocation, uint64_t update, uint64_t update_return, uint64_t root, uint64_t layout,
            auto word) {
        constexpr uint64_t intermediary_depth = 0x50, producer_depth = 0x70, producer_rbp = 0x1a8;
        if (args.rip != site.call_pc || args.rbp != update || update < producer_depth + producer_rbp ||
            update > UINT64_MAX - 15 || args.rsp != update - 0x40 || (args.rsp & 15) ||
            !root || root > UINT64_MAX - site.receiver_offset - site.member_offset - 7 ||
            !allocation.generation || allocation.descriptor != site.dcb || !layout || !site.intermediary ||
            word(update + 8) != update_return || word(site.published_root_slot) != root)
            return {};
        const auto receiver = root + site.receiver_offset;
        if (args.rax != receiver || word(update - 0x20) != receiver) return {};
        const auto target = word(receiver + site.member_offset);
        if (target != site.intermediary) return {};
        const auto producer = update - producer_depth;
        return PostSamplerUcPin{{allocation, update, producer - 0x38, layout}, receiver, target,
                                producer, update - intermediary_depth};
    }

    bool matches(const PostSamplerUcProfile& site, const cpu::Registers& args, uint64_t wrapper_return,
                 uint64_t update_return, auto word) const {
        const auto sp = producer_frame - 0x1a8;
        return args.rsp == sp && args.rbp == sp + 0x38 && target == site.intermediary &&
               word(args.rbp) == producer_frame && word(args.rbp + 8) == wrapper_return &&
               word(producer_frame) == intermediary_frame && word(producer_frame + 8) == site.intermediary_return &&
               word(intermediary_frame) == origin.invocation && word(intermediary_frame + 8) == site.call_return &&
               word(origin.invocation + 8) == update_return && word(origin.invocation - 0x20) == receiver;
    }
};
}
