// Independently check the indexed display grammar. Never synthesize a
// register bank, retire a sync event or infer that a program was bound.
#include "../../experiments/live/scoped_indexed_plan.hpp"
#include <string>
#include <string_view>

namespace shader_steps {
std::string indexed_plan(const ps5::gpu::SubmissionCapture& capture) {
    using namespace ps5;
    if (capture.origin != gpu::Origin::live || capture.queue_id != 1) return {};
    const auto& words = capture.commands.words;
    for (size_t at = 0; at < words.size();) {
        const auto header = words[at];
        if (header == 0xc0021018u) {
            try {
                const auto plan = runtime::live_profile::plan_scoped_indexed(capture);
                if (plan.render_wait != at || plan.draws.empty()) return "unplanned";
                auto result = "indexed\t" + std::to_string(at) + "\t" + std::to_string(plan.effects.size());
                for (const auto draw : plan.draws) result += "\t" + std::to_string(draw);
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
        at += length;
    }
    return {};
}
}
