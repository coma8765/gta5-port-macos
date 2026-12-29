#include "realtime_launch.hpp"
#include "window_shader_config.hpp"
#include "../gpu/realtime_shader_fixture.hpp"

#include <bit>
#include <fstream>
#include <iostream>
#include <thread>

using namespace ps5;
using namespace ps5::runtime::live_profile;
namespace fs = std::filesystem;

namespace {
// Extend the synthetic replay fixture with the relocated AGC metadata read
// by first_draw. The primitive's direct tables use user words 8 and 10.
gpu::SubmissionCapture submission(std::string_view mode) {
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
    return input;
}
}

int main(int argc, char** argv) try {
    if (argc != 3) return 2;
    const fs::path root = argv[1];
    const std::string_view mode = argv[2];
    RealtimeOptions options;
    options.shader_library = root / "library";
    options.async_gpu = false;
    if (mode == "external") {
        options.shader_requests = root / mode;
        auto stale = submission(mode);
        ++stale.sequence;
        shader_fixture::write_pack(stale, root / "stale");
    } else if (mode != "prepared") {
        options.shader_store = root / "store";
        options.prepare_shaders = true;
        const bool missing = mode == "missing" || mode == "malformed" || mode == "required" || mode == "offline";
        auto tools = automatic_window_tools(true, true, false, false,
            missing ? nullptr : std::getenv("PS5_WINDOW_SHADER_EXPORTER"), std::getenv("METAL_BIN_DIR"),
            {}, missing ? root / "absent" : fs::path{LIVE_SHADER_ROOT});
        if (missing) options.shader_compiler_error = tools->error;
        else {
            if (!tools->error.empty()) {
                std::cerr << tools->error << '\n';
                return 77;
            }
            options.shader_exporter = tools->root;
            options.shader_requests = root / mode;
        }
    }
    std::stop_source stop;
    std::function<void(std::stop_token)> start;
    auto render = session_renderer(options, &start);
    if (start) start(stop.get_token());
    // Exercise both the worker cancellation path and the explicit external
    // handoff. The latter returns a complete pack for a different sequence.
    std::jthread signal;
    if (mode == "cancel" || mode == "external") {
        signal = std::jthread([&](std::stop_token done) {
            const auto directory = options.shader_requests / "1";
            while (!done.stop_requested() && !fs::exists(directory / "ready"))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (done.stop_requested()) return;
            if (mode == "cancel") stop.request_stop();
            else {
                for (const auto name : {"export", "pack"})
                    fs::rename(root / "stale" / name, directory / name);
                std::ofstream(directory / "export.ready") << "1\n";
            }
        });
    }
    auto engine = cpu::unicorn();
    runtime::Result result;
    const auto& input = result.draw_inputs.emplace().enriched.emplace(submission(mode));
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
    auto token = mode == "foreign" ? std::stop_source{}.get_token() : stop.get_token();
    bool retired = false;
    const auto completed = render(request, *engine, token, [&](const RealtimeCompletion&) {
        if (mode == "writeback") throw std::runtime_error("scoped_write_failed");
        if (retired) throw std::runtime_error("duplicate_flip");
        retired = true;
    });
    if (!retired) throw std::runtime_error("missing_flip");
    std::cout.write(reinterpret_cast<const char*>(completed.rgba.data()), completed.rgba.size());
} catch (const gpu::Error& e) {
    std::cerr << "reason=" << e.reason << '\n';
    return std::string_view(e.reason) == "metal_unavailable" ? 77 : 1;
} catch (const std::exception& e) {
    std::cerr << "reason=" << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
