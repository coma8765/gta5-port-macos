#include "gpu/first_draw_inputs.hpp"
#include "mixed_sequence.hpp"

#include <cstring>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class Fn>
void expect_error(Fn&& fn, std::string_view reason) {
    try {
        fn();
    } catch (const Error& error) {
        check(error.reason == reason, "unexpected first-draw error");
        return;
    }
    throw std::runtime_error("first-draw error was not raised");
}

FrameCommands frame_of(const SubmissionCapture& capture) {
    std::vector<Snapshot> resources;
    for (const auto& resource : capture.resources)
        resources.push_back({resource.address, resource.bytes});
    return CommandReducer{}.reduce_frame({capture.commands.words, resources},
                                          capture.commands.address, FramePolicy::generic);
}

const CommandEvent& first_draw(const FrameCommands& frame) {
    for (const auto& event : frame.events)
        if (const auto* draw = std::get_if<CommandEvent>(&event))
            if (draw->kind == CommandKind::draw) return *draw;
    throw std::runtime_error("missing fixture draw");
}

void append_partial_fill_before_first_draw(SubmissionCapture& capture, Address output) {
    const auto frame = frame_of(capture);
    const auto& draw = first_draw(frame);
    constexpr Address kernel = 0x300000000;
    const Word records = 64;
    std::vector<Word> packet{
        0xc0037600, 0x207, 64, 1, 1,
        0xc0027600, 0x20c, Word(kernel >> 8), Word(kernel >> 40),
        0xc0027600, 0x212, 0x402c0041, 0x90,
        0xc0087600, 0x240, Word(output + 16), Word(output >> 32) | 0x100000,
        records, 0x4bfac, 0, 0, 0, 0,
        0xc0031500, records, 1, 1, 0x61};
    capture.commands.words.insert(capture.commands.words.begin() + draw.offset,
                                   packet.begin(), packet.end());
}

void rewrite_window_register(SubmissionCapture& capture, bool present, Word value) {
    for (auto& resource : capture.resources)
        for (std::size_t i = 0; i + sizeof(Word) * 2 <= resource.bytes.size(); i += sizeof(Word) * 2) {
            Word reg = 0;
            std::memcpy(&reg, resource.bytes.data() + i, sizeof(reg));
            if (reg != 0x80) continue;
            // Keep the context table length fixed by repeating its shader
            // mask write when the fixture omits the window offset.
            const Word replacement = present ? 0x80 : 0x8f;
            const Word data = present ? value : 15;
            std::memcpy(resource.bytes.data() + i, &replacement, sizeof(replacement));
            std::memcpy(resource.bytes.data() + i + sizeof(Word), &data, sizeof(data));
        }
}

void positive_and_scalar_needs() {
    auto capture = mixed_sequence::fixture(false, 1);
    const auto plan = first_draw_inputs(capture);
    check(plan.profile == fragment_resource::Profile::modulated, "first profile mismatch");
    check(plan.all_dependencies_captured && plan.dimensions_valid,
          "verified first-draw dependencies were not complete");
    check(plan.surface_history_valid, "first-draw surface history was not proven");
    bool sample = false, target = false, parameters = false, phase = false;
    bool descriptor = false;
    for (const auto& dependency : plan.dependencies) {
        sample |= dependency.kind == FirstDrawDependencyKind::sampled_image &&
                  dependency.produced_by_fill && !dependency.captured &&
                  dependency.producer_offset.has_value();
        target |= dependency.kind == FirstDrawDependencyKind::target &&
                  dependency.produced_by_fill && dependency.producer_offset.has_value() &&
                  dependency.surface_version.has_value();
        parameters |= dependency.kind == FirstDrawDependencyKind::fragment_parameters &&
                      dependency.bytes == 8;
        phase |= dependency.kind == FirstDrawDependencyKind::fragment_phase &&
                 dependency.bytes == 4;
        descriptor |= dependency.kind == FirstDrawDependencyKind::vertex_descriptor &&
                      dependency.captured && dependency.bytes == 32;
    }
    check(sample && target && parameters && phase && descriptor,
          "first-draw producer needs were not reported");
}

void captured_linear_dependency() {
    auto capture = mixed_sequence::fixture(false, 1);
    const auto offset = first_draw_inputs(capture).draw_offset;
    constexpr Address atlas = 0x1750000;
    constexpr CapturedLinearImage source{{Word(atlas >> 8), 0xc3800000, (255u << 14) | 15,
                                          0xd0000fac, 0, 0x700000, 0, 0},
                                         {atlas, 65536}};
    const std::array<Word, 10> packet{0xc0087600, 0x0c, source.descriptor[0], source.descriptor[1],
        source.descriptor[2], source.descriptor[3], source.descriptor[4], source.descriptor[5],
        source.descriptor[6], source.descriptor[7]};
    capture.commands.words.insert(capture.commands.words.begin() + offset, packet.begin(), packet.end());
    expect_error([&] { (void)first_draw_inputs(capture); }, "unsupported_tiled_image");
    auto wrong = source;
    wrong.descriptor[0]++;
    expect_error([&] { (void)first_draw_inputs(capture, true, WindowOffset::unknown, std::span{&wrong, 1}); },
                 "unsupported_tiled_image");
    const auto plan = first_draw_inputs(capture, true, WindowOffset::unknown, std::span{&source, 1});
    const auto sampled = std::ranges::find(plan.dependencies, FirstDrawDependencyKind::sampled_image,
                                           &FirstDrawDependency::kind);
    check(sampled != plan.dependencies.end() && sampled->address == atlas && sampled->bytes == 65536 &&
          !sampled->produced_by_fill && !plan.all_dependencies_captured && plan.fragment_phase_prefix.has_value(),
          "linear input invalidated the separate scalar capture or claimed a fill");
}

void retain_complete_dependencies_on_invalid_dimensions() {
    auto capture = mixed_sequence::fixture(false, 1);
    const auto dimensions = std::ranges::find(capture.resources, Address{0x14000},
                                               &Resource::address);
    check(dimensions != capture.resources.end(), "missing dimensions fixture");
    dimensions->bytes.assign(8, 0);
    const auto plan = first_draw_inputs(capture);
    check(!plan.dimensions_valid, "zero dimensions were accepted");
    check(plan.all_dependencies_captured,
          "owned dependencies were incorrectly coupled to renderer dimensions");
}

void reject_partial_fill() {
    auto capture = mixed_sequence::fixture(false, 1);
    const auto plan = first_draw_inputs(capture);
    Address sample = 0;
    for (const auto& dependency : plan.dependencies)
        if (dependency.kind == FirstDrawDependencyKind::sampled_image) sample = dependency.address;
    check(sample != 0, "missing sampled image dependency");
    append_partial_fill_before_first_draw(capture, sample);
    expect_error([&] { (void)first_draw_inputs(capture); }, "partial_fill_alias");
}

void standalone_release_write_provenance() {
    const auto baseline = mixed_sequence::fixture(false, 1);
    const auto plan = first_draw_inputs(baseline);
    const auto dependency = [&](FirstDrawDependencyKind kind) -> const FirstDrawDependency& {
        const auto it = std::ranges::find(plan.dependencies, kind, &FirstDrawDependency::kind);
        check(it != plan.dependencies.end(), "missing release fixture dependency");
        return *it;
    };
    const auto& target = dependency(FirstDrawDependencyKind::target);
    const auto& sampled = dependency(FirstDrawDependencyKind::sampled_image);
    const auto with_release = [&](Address address, Word data_select) {
        auto capture = baseline;
        const std::array<Word, 8> release{
            0xc0064900, 0x514, data_select << 29, Word(address), Word(address >> 32),
            0xffff00ff, 0, 0};
        capture.commands.words.insert(capture.commands.words.begin() + plan.draw_offset,
                                      release.begin(), release.end());
        return capture;
    };
    const auto reject_alias = [&](Address address, Word data_select, std::size_t bytes) {
        try {
            (void)first_draw_inputs(with_release(address, data_select));
        } catch (const Error& error) {
            check(std::string_view(error.reason) == "first_draw_release_alias" &&
                      error.offset == plan.draw_offset && error.address == address &&
                      error.bytes == bytes,
                  "standalone release diagnostic did not identify the write");
            return;
        }
        throw std::runtime_error("aliased standalone release write was accepted");
    };
    reject_alias(target.address, 1, sizeof(Word));
    reject_alias(sampled.address + sampled.bytes - sizeof(Address), 4, sizeof(Address));
    reject_alias(baseline.commands.address, 1, sizeof(Word));
    const auto frame = frame_of(baseline);
    const auto shader = fragment_resource::bound_entry(baseline, first_draw(frame), false);
    reject_alias(shader.binding.entry(), 1, sizeof(Word));

    const auto disjoint_address = target.address + target.bytes;
    expect_error([&] { (void)first_draw_inputs(with_release(disjoint_address + sizeof(Word), 4)); },
                 "invalid_first_draw_release_range");
    const auto disjoint = first_draw_inputs(with_release(disjoint_address, 2));
    check(disjoint.all_dependencies_captured && disjoint.surface_history_valid,
          "disjoint standalone release invalidated first-draw provenance");
    const auto no_store = first_draw_inputs(with_release(target.address, 0));
    check(no_store.all_dependencies_captured && no_store.surface_history_valid,
          "standalone release with no store invalidated first-draw provenance");
}

void reject_missing_fill_program() {
    auto capture = mixed_sequence::fixture(false, 1);
    const auto frame = frame_of(capture);
    const auto& draw = first_draw(frame);
    for (const auto& event : frame.events) {
        const auto* command = std::get_if<CommandEvent>(&event);
        if (!command || command->kind != CommandKind::dispatch || command->offset >= draw.offset)
            continue;
        const auto footprint = decode_fill_footprint(*command);
        const auto old_size = capture.resources.size();
        std::erase_if(capture.resources, [&](const auto& resource) {
            return resource.address <= footprint.program &&
                   footprint.program - resource.address <= resource.bytes.size() &&
                   fill_words * sizeof(Word) <= resource.bytes.size() -
                       (footprint.program - resource.address);
        });
        check(capture.resources.size() + 1 == old_size, "fill program fixture was not found");
        expect_error([&] { (void)first_draw_inputs(capture); }, "missing_fill_program");
        return;
    }
    throw std::runtime_error("missing fill producer fixture");
}

void reject_stale_prefill_alias() {
    auto capture = mixed_sequence::fixture(false, 1);
    const auto plan = first_draw_inputs(capture);
    Address sample = 0;
    std::size_t sample_bytes = 0;
    for (const auto& dependency : plan.dependencies)
        if (dependency.kind == FirstDrawDependencyKind::sampled_image) {
            sample = dependency.address;
            sample_bytes = dependency.bytes;
        }
    check(sample != 0 && sample_bytes != 0, "missing sampled image dependency");
    capture.resources.push_back({sample, std::vector<uint8_t>(sample_bytes)});
    expect_error([&] { (void)first_draw_inputs(capture); }, "fill_resource_alias");
}

void reset_window_contract() {
    auto missing = mixed_sequence::fixture(false, 1);
    missing.commands.words[1] = 0;
    rewrite_window_register(missing, false, 0);
    check(first_draw_inputs(missing).surface_history_valid,
          "verified zero reset did not permit missing window state");

    auto unknown = mixed_sequence::fixture(false, 1);
    unknown.commands.words[1] = 1;
    rewrite_window_register(unknown, false, 0);
    expect_error([&] { (void)first_draw_inputs(unknown); }, "unknown_window_offset");
    expect_error([&] { (void)first_draw_inputs(unknown, false, WindowOffset::verified_reset_zero); },
                 "unknown_window_offset");

    auto followup = missing;
    followup.commands.words.erase(followup.commands.words.begin(), followup.commands.words.begin() + 2);
    followup.commands.address += 2 * sizeof(Word);
    expect_error([&] { (void)first_draw_inputs(followup); }, "unknown_window_offset");
    check(first_draw_inputs(followup, false, WindowOffset::verified_reset_zero).surface_history_valid,
          "verified suspend did not permit missing window state in a bare flip");

    auto explicit_window = mixed_sequence::fixture(false, 1);
    explicit_window.commands.words[1] = 0;
    rewrite_window_register(explicit_window, true, 1);
    expect_error([&] { (void)first_draw_inputs(explicit_window); }, "unsupported_window_offset");
}

void later_unknown_fragment_does_not_block() {
    auto capture = mixed_sequence::fixture(false, 2);
    const auto frame = frame_of(capture);
    const CommandEvent* second = nullptr;
    bool seen_first = false;
    for (const auto& event : frame.events) {
        const auto* draw = std::get_if<CommandEvent>(&event);
        if (!draw || draw->kind != CommandKind::draw) continue;
        if (!seen_first) seen_first = true;
        else { second = draw; break; }
    }
    check(second, "missing later draw fixture");
    const auto entry = fragment_resource::bound_entry(capture, *second, false);
    auto resource = std::ranges::find(capture.resources, entry.resource.address,
                                      &Resource::address);
    check(resource != capture.resources.end(), "later fragment resource missing");
    const auto offset = entry.binding.entry() - resource->address;
    const Word invalid = 0xdeadbeef;
    std::memcpy(resource->bytes.data() + offset, &invalid, sizeof(invalid));
    const auto plan = first_draw_inputs(capture);
    check(plan.profile == fragment_resource::Profile::modulated,
          "later fragment mutation blocked first draw");
}

void main_test() {
    positive_and_scalar_needs();
    captured_linear_dependency();
    retain_complete_dependencies_on_invalid_dimensions();
    reject_partial_fill();
    standalone_release_write_provenance();
    reject_missing_fill_program();
    reject_stale_prefill_alias();
    reset_window_contract();
    later_unknown_fragment_does_not_block();
}
}

int main() {
    try {
        main_test();
    } catch (const Error& error) {
        throw std::runtime_error(error.reason ? error.reason : "gpu error");
    }
}
