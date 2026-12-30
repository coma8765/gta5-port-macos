#pragma once
#include "realtime_launch.hpp"
#include "../gpu/realtime_shader_fixture.hpp"

#include <bit>

namespace automatic_fixture {
using namespace ps5;
using namespace ps5::runtime::live_profile;

// Extend the synthetic replay fixture with the relocated AGC metadata read
// by first_draw. The primitive's direct tables use user words 8 and 10.
inline gpu::SubmissionCapture submission(std::string_view mode) {
    using namespace shader_fixture;
    auto input = capture();
    auto& metadata = resource(input, vertex + 65536);
    std::array<Word, 94> header;
    if (metadata.bytes.size() != sizeof header) throw std::runtime_error("fixture_header_size");
    std::memcpy(header.data(), metadata.bytes.data(), sizeof header);
    auto pointer = [&](size_t index, size_t offset) {
        const Address address = metadata.address + offset;
        header[index] = Word(address);
        header[index + 1] = Word(address >> 32);
    };
    pointer(12, 208);
    header[20] = 2;
    pointer(24, 184);
    header[35] = 11;
    std::fill_n(header.begin() + 46, 4, UINT32_MAX);
    header[50] = 0xffff0008;
    header[51] = 10;
    header[52] = 0x00040000;
    header[53] = 0x00040401;
    std::memcpy(metadata.bytes.data(), header.data(), sizeof header);

    // Supply pixel input, color export and shader mode registers and the
    // full static storage range accessed by the modulation program.
    auto& words = input.commands.words;
    const Word extra[]{0x1b3, 2, 0x1b4, 2, 0x203, 0x10, 0x1c5, 4, 0x2d5, 0x02002000, 0x207, 0,
                       0x200, 0, 0x205, 0, 0x292, 2, 0x204, 0};
    auto& context = resource(input, 0x31000).bytes;
    const auto offset = context.size();
    context.resize(offset + sizeof extra);
    std::memcpy(context.data() + offset, extra, sizeof extra);
    const auto table = std::ranges::find(words, 0x31000);
    if (words.end() - table < 4) throw std::runtime_error("fixture_context");
    table[3] += std::size(extra) / 2;
    words.insert(words.end() - 3, {0xc0017600, 0xa, 0x20034000, 0xc0017600, 0x8a, 0x80012000});
    auto& storage = resource(input, 0x15570);
    storage.address = 0x15000;
    storage.bytes.resize(1396);
    if (mode == "invalid") {
        // Introduce an unsupported depth state only on the second draw.
        // The worker can still compile and import both pairs successfully.
        const Word depth[]{0x200, 1};
        std::memcpy(resource(input, 0x34000).bytes.data(), depth, sizeof depth);
        words.insert(words.end(), {0xc0039f00, 0x34000, 0, 0x80000000, 1});
    }
    // Only the first draw's key survives. The second binds a different
    // vertex stream covering the full surface instead of one quadrant.
    if (mode == "subset" || mode == "warm" || mode == "offline" || mode == "all" || mode == "mutable" ||
        mode == "required" || mode == "invalid")
        words.insert(words.end(), {0xc0017600, 0x94, 0x10000, 0xc0012d00, 6, 2});
    if (mode == "mutable") std::ranges::replace(words, 0xff0000ffu, 0xff00ff00u);
    if (mode == "descriptor") {
        // Keep the table address but bind the separate full-screen stream.
        resource(input, shader_fixture::table).bytes = resource(input, 0x10000).bytes;
    }
    if (mode == "swapped") {
        // Keep the same red source, descriptors and shader address. Change
        // only the fragment program's pack(v4,v5) to pack(v5,v4) for green.
        static_assert(batch_shaders::modulation[34] == 0x5e100b04);
        constexpr Word swap_rg = 0x5e100905;
        auto& code = resource(input, fragment).bytes;
        std::memcpy(code.data() + 34 * sizeof(Word), &swap_rg, sizeof swap_rg);
    }
    if (mode == "rebound") {
        // Replace the six vertices in place. The shader key still matches,
        // but replay must fetch this full-screen quad from the current guest.
        const auto& quad = resource(input, 0x1000000).bytes;
        auto& stream = resource(input, vertices).bytes;
        if (quad.size() > stream.size()) throw std::runtime_error("fixture_vertex_range");
        std::ranges::copy(quad, stream.begin());
    }
    return input;
}

inline RealtimeCompletion render_submission(const SessionRender& render, const gpu::SubmissionCapture& original,
                                             std::stop_token token, const SessionCommit& commit) {
    auto engine = cpu::unicorn();
    runtime::Result result;
    const auto& input = result.draw_inputs.emplace().enriched.emplace(original);
    auto& registration = result.submission_registration.emplace();
    registration.handle = 1;
    registration.addresses = {0x200100000};
    registration.attribute = std::bit_cast<std::array<uint8_t, 80>>(
        std::array<uint32_t, 20>{0, 0, 0, 320, 180, 0, 0, 0, 0, 0x80000000});
    const auto memory = shader_fixture::snapshots(input);
    const auto frame = gpu::CommandReducer{}.reduce_frame({input.commands.words, memory},
        input.commands.address, gpu::FramePolicy::generic);
    const auto attachment = runtime::match_registered_attachment(frame, registration);
    engine->map(input.commands.address, 65536, 6);
    engine->protect_data(input.commands.address, 65536, 6);
    engine->map(0x200000000, 4 * 0x100000, 6);
    engine->protect_data(0x200000000, 4 * 0x100000, 6);
    const RealtimeSubmission request{input, registration, frame, attachment, {}, false, result};
    const auto check_input = [&] {
        if (result.submission_for_file() != original) throw std::runtime_error("submission_modified");
    };
    RealtimeCompletion completed;
    try {
        completed = render(request, *engine, token, commit);
    } catch (...) {
        check_input();
        throw;
    }
    check_input();
    return completed;
}
}
