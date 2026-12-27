#include "gpu/metal/observed_batch.hpp"
#include "mixed_sequence.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

SubmissionCapture generated() {
    return decode_submission(encode_submission(mixed_sequence::fixture(false, 1)));
}

void rewrite_first_source_to_target(SubmissionCapture& capture) {
    std::vector<Snapshot> memory;
    for (const auto& resource : capture.resources) memory.push_back({resource.address, resource.bytes});
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                      capture.commands.address,
                                                      FramePolicy::generic);
    const CommandEvent* draw = nullptr;
    for (const auto& event : frame.events)
        if (const auto* candidate = std::get_if<CommandEvent>(&event))
            if (candidate->kind == CommandKind::draw) { draw = candidate; break; }
    check(draw, "missing first draw");
    const auto source_lo = draw->require(0x2c0c), source_hi = draw->require(0x2c0d);
    const auto target_lo = draw->require(0xa318), target_hi = draw->require(0xa390);
    const Word rewritten_hi = (source_hi & 0xc3800000u) | target_hi;
    bool changed = false;
    for (auto& resource : capture.resources) {
        for (std::size_t at = 0; at + 16 * sizeof(Word) <= resource.bytes.size(); at += sizeof(Word) * 2) {
            Word reg = 0, value = 0, next = 0, next_value = 0;
            std::memcpy(&reg, resource.bytes.data() + at, sizeof(reg));
            std::memcpy(&value, resource.bytes.data() + at + 4, sizeof(value));
            std::memcpy(&next, resource.bytes.data() + at + 8, sizeof(next));
            std::memcpy(&next_value, resource.bytes.data() + at + 12, sizeof(next_value));
            if (reg == 0xc && value == source_lo && next == 0xd && next_value == source_hi) {
                std::memcpy(resource.bytes.data() + at + 4, &target_lo, sizeof(target_lo));
                std::memcpy(resource.bytes.data() + at + 12, &rewritten_hi, sizeof(rewritten_hi));
                changed = true;
                break;
            }
        }
        if (changed) break;
    }
    check(changed, "first source descriptor not found");
    std::vector<Snapshot> rewritten_memory;
    for (const auto& resource : capture.resources)
        rewritten_memory.push_back({resource.address, resource.bytes});
    const auto rewritten = CommandReducer{}.reduce_frame({capture.commands.words, rewritten_memory},
                                                           capture.commands.address,
                                                           FramePolicy::generic);
    for (const auto& event : rewritten.events) {
        const auto* candidate = std::get_if<CommandEvent>(&event);
        if (!candidate || candidate->kind != CommandKind::draw) continue;
        const auto fragment = resolve_draw_fragment(capture, *candidate, candidate->require(0xa1b6));
        const auto sampled = draw_surfaces(*candidate, fragment.profile);
        check(sampled[0] && sampled[0]->address == tiled_target(*candidate).address,
              "source descriptor rewrite did not reach first draw");
        return;
    }
    throw std::runtime_error("rewritten first draw missing");
}

void make_source_transparent(SubmissionCapture& capture) {
    const auto frame = [&] {
        std::vector<Snapshot> memory;
        for (const auto& resource : capture.resources) memory.push_back({resource.address, resource.bytes});
        return CommandReducer{}.reduce_frame({capture.commands.words, memory}, capture.commands.address,
                                              FramePolicy::generic);
    }();
    const auto& draw = [&]() -> const CommandEvent& {
        for (const auto& event : frame.events)
            if (const auto* candidate = std::get_if<CommandEvent>(&event))
                if (candidate->kind == CommandKind::draw) return *candidate;
        throw std::runtime_error("missing first draw");
    }();
    for (std::size_t i = 0; i + 10 < draw.offset; ++i) {
        if (capture.commands.words[i] != 0xc0087600 || capture.commands.words[i + 1] != 0x240 ||
            capture.commands.words[i + 2] != 0 || (capture.commands.words[i + 3] & 0xff) != 2)
            continue;
        std::fill_n(capture.commands.words.begin() + i + 6, 4, 0);
    }
}

void move_first_triangle_outside_clip(SubmissionCapture& capture) {
    const auto plan = first_draw_inputs(capture);
    const auto vertex = std::ranges::find_if(plan.dependencies, [](const auto& dependency) {
        return dependency.kind == FirstDrawDependencyKind::vertex;
    });
    check(vertex != plan.dependencies.end(), "missing first vertex dependency");
    auto resource = std::ranges::find(capture.resources, vertex->address, &Resource::address);
    check(resource != capture.resources.end() && resource->bytes.size() >= 6 * 32,
          "missing first vertex bytes");
    const std::array<std::array<float, 2>, 6> positions{{
        {10000.f, 10000.f}, {11000.f, 10000.f}, {10000.f, 11000.f},
        {12000.f, 12000.f}, {13000.f, 12000.f}, {12000.f, 13000.f}}};
    for (std::size_t i = 0; i < positions.size(); ++i)
        std::memcpy(resource->bytes.data() + i * 32, positions[i].data(), 2 * sizeof(float));
}

void outside_clip_reports_no_coverage(BatchRenderer& renderer) {
    auto capture = generated();
    move_first_triangle_outside_clip(capture);
    const ObservedBatch batch(capture, ObservedBatch::Mode::first_draw);
    std::vector<uint8_t> rgba;
    bool visible = true;
    const int rc = batch.run_visibility(renderer, rgba, visible);
    if (rc == 77) throw Error{"unsupported_metal", 0};
    check(rc == 0 && !visible, "off-clip triangle reported Metal coverage");
    check(!rgba.empty() && std::ranges::all_of(rgba, [](uint8_t byte) { return byte == 0; }),
          "off-clip triangle changed the target");
}

void transparent_equal_surfaces_still_report_coverage(BatchRenderer& renderer) {
    auto capture = generated();
    make_source_transparent(capture);
    const ObservedBatch batch(capture, ObservedBatch::Mode::first_draw);
    const auto& dependencies = batch.dependencies(0);
    check(dependencies.sampled[0] && dependencies.sampled[0]->address != dependencies.before.address,
          "transparent control aliases source and target");
    std::vector<uint8_t> rgba;
    bool visible = false;
    const int rc = batch.run_visibility(renderer, rgba, visible);
    if (rc == 77) throw Error{"unsupported_metal", 0};
    check(rc == 0 && visible, "transparent draw lacked Metal visibility evidence");
    check(!rgba.empty() && std::ranges::all_of(rgba, [](uint8_t byte) { return byte == 0; }),
          "transparent control changed pixels");
}

void shifted_slice(BatchRenderer& renderer, const std::vector<uint8_t>& expected) {
    auto capture = generated();
    constexpr Word first = 5, count = 9;
    using mixed_sequence::resource;
    using mixed_sequence::bytes;
    const auto offset = first_draw_inputs(capture).draw_offset;
    resource(capture, 0x41800) = bytes(0x41800, {0x242, 4, 0x24a, first});
    capture.commands.words.at(offset + 1) = count;
    const auto capacity = [&](Word records) {
        resource(capture, 0x10000) = bytes(0x10000, {0x1000000, 0x200000, records, 0x4dfac,
                                                    0x1000010, 0x200000, records, 0x38fac});
    };
    // Only the selected range is captured. A degenerate triangle precedes
    // the original quad so both the offset and full count matter.
    auto& vertices = resource(capture, 0x1000000);
    vertices.address += first * 32;
    vertices.bytes.insert(vertices.bytes.begin(), 3 * 32, 0);
    capacity(first + count);
    const ObservedBatch batch(capture, ObservedBatch::Mode::first_draw);
    std::vector<uint8_t> actual;
    check(batch.run(renderer, actual) == 0 && actual == expected, "shifted vertex slice changed pixels");

    capacity(first + count - 1);
    try {
        ObservedBatch bad(capture, ObservedBatch::Mode::first_draw);
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "invalid_vertex_shape", "wrong vertex capacity diagnostic");
        return;
    }
    throw std::runtime_error("first draw exceeded descriptor capacity");
}

int visibility_and_repeat(BatchRenderer& renderer) {
    const auto capture = generated();
    const ObservedBatch batch(capture, ObservedBatch::Mode::first_draw);
    check(batch.draw_count() == 1, "first-draw mode emitted more than one draw");
    std::vector<uint8_t> first, second;
    bool visible_by_query = false;
    const int first_rc = batch.run_visibility(renderer, first, visible_by_query);
    if (first_rc == 77) return 77;
    if (first_rc != 0) throw std::runtime_error("first generated draw failed rc=" + std::to_string(first_rc));
    const int second_rc = batch.run(renderer, second);
    if (second_rc == 77) return 77;
    if (second_rc != 0 || second != first)
        throw std::runtime_error("repeated generated draw failed rc=" + std::to_string(second_rc));
    check(first.size() == 320u * 180u * 4u, "first-draw readback extent");
    const std::array<uint8_t, 4> expected{255, 64, 128, 255};
    const std::array<uint8_t, 4> clear{0, 0, 0, 255};
    bool visible = false;
    for (std::size_t i = 0; i < first.size(); i += 4) {
        check(std::equal(expected.begin(), expected.end(), first.begin() + i),
              "first-draw pixel mismatch");
        visible |= !std::equal(clear.begin(), clear.end(), first.begin() + i);
    }
    check(visible, "first-draw visibility was not observed");
    check(visible_by_query, "Metal visibility query did not observe coverage");
    shifted_slice(renderer, first);
    return 0;
}

void reject_invalid_controls() {
    auto dimensions = generated();
    auto it = std::ranges::find(dimensions.resources, Address{0x14000}, &Resource::address);
    check(it != dimensions.resources.end(), "dimensions fixture missing");
    it->bytes.assign(8, 0);
    bool rejected_dimensions = false;
    try {
        ObservedBatch bad(dimensions, ObservedBatch::Mode::first_draw);
        (void)bad;
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "first_draw_not_renderable",
              "wrong zero-dimensions diagnostic");
        rejected_dimensions = true;
    }
    check(rejected_dimensions, "zero dimensions were accepted by first-draw mode");

    auto feedback = generated();
    rewrite_first_source_to_target(feedback);
    try {
        ObservedBatch bad(feedback, ObservedBatch::Mode::first_draw);
        (void)bad;
    } catch (const Error& error) {
        check(std::string_view(error.reason) == "surface_feedback",
              "transparent feedback was not rejected before rendering");
        return;
    }
    throw std::runtime_error("transparent identical source/target was accepted");
}
}

int main() {
    try {
        BatchRenderer renderer;
        if (const int rc = visibility_and_repeat(renderer); rc != 0) return rc;
        transparent_equal_surfaces_still_report_coverage(renderer);
        outside_clip_reports_no_coverage(renderer);
        reject_invalid_controls();
    } catch (const Error& error) {
        if (std::string_view(error.reason) == "unsupported_metal") return 77;
        throw std::runtime_error(error.reason ? error.reason : "first-draw Metal error");
    }
}
