#pragma once
#include "archive_sample_view.hpp"
#include "runtime/selected_executable.hpp"
#include <sstream>

namespace golden {
// Metal argument indices alone don't identify the guest resources. Serialize
// the binding plan field by field, without native padding or pointer values.
struct Interface {
    unsigned formats{}, write_mask{}, flat_inputs{};

    std::string digest(const archive_graphics::MetalStage& stage) const {
        std::ostringstream out;
        auto fields = [&](auto... values) { ((out << values << ' '), ...); };
        auto offset = [&](const archive_graphics::ScalarOffset& expr) {
            fields(expr.terms.size());
            for (const auto& t : expr.terms) fields(t.op, t.value, t.word);
        };
        auto descriptor = [&](const archive_graphics::DescriptorRef& d) {
            if (d.program) throw std::runtime_error("unbound golden program reference");
            fields(d.load, d.word, d.computed.size());
            for (const auto& expr : d.computed) offset(expr);
        };
        fields(formats, write_mask, flat_inputs, stage.m0, stage.flat, stage.position,
               stage.user_words, stage.user_slot);
        for (auto mask : stage.varyings) fields(mask);
        fields(stage.reads.size());
        for (const auto& r : stage.reads) {
            if (r.program) throw std::runtime_error("unbound golden program read");
            fields(r.sgpr, r.offset, r.bytes, r.raw, r.parent, r.parent_word, r.slot);
            offset(r.soffset);
            fields(r.expected_zero_f32.has_value(), r.expected_zero_f32.value_or(false),
                   r.predicate.has_value());
            if (r.predicate) fields(unsigned(r.predicate->op), r.predicate->word, r.predicate->expected);
        }
        fields(stage.samples.size());
        for (const auto& s : stage.samples) {
            descriptor(s.image);
            descriptor(s.sampler);
            fields(s.volume, s.load);
        }
        fields(stage.buffers.size());
        for (const auto& b : stage.buffers) {
            descriptor(b.descriptor);
            fields(b.extent, b.formatted_words, b.slot, b.shape_slot, b.formatted_offset, unsigned(b.typed));
            offset(b.base_offset);
        }
        return ps5::runtime::source_sha256(out.str());
    }
};

// Views borrow the same immutable submission throughout synchronous readback.
struct Inputs {
    std::vector<archive_graphics::Bound> scalar;
    std::vector<ps5::gpu::BufferView> indexed;
    std::vector<archive_graphics::SampleView> images;
    std::span<const uint32_t> prefix;
};

struct Pair {
    const archive_graphics::MetalStage& vertex;
    Inputs vertex_inputs, pixel_inputs;
};

#ifdef CHECK_METAL
// Empty only if there is no device. All other errors fail the Metal phase.
std::string draw(const archive_graphics::MetalStage&, const Interface&, bool pixel, const Pair* pair = nullptr);
#endif
} // namespace golden
