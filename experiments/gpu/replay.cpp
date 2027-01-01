#include "offline_stream.hpp"
#include "gpu/bridge.hpp"
#include "gpu/capture.hpp"
#include "gpu/vertex_views.hpp"
#include "readback.hpp"
#include "mixed.hpp"
#include "rdna_replay.hpp"
#include "pixel_replay.hpp"
#include "diagnostics.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string_view>

using namespace ps5::gpu;

namespace {
struct Report {
    const char* source = "unknown";
    Word queue_id{};
    std::size_t sequence{};
    Address submit_pc{};
    Word fence{};

    // Origin is a claim by the file. Even a live-tagged capture is only replayed.
    void write(const Error* error = nullptr) const {
        std::cout << R"({"mode":"offline_replay","presented":false,"source":)" << std::quoted(source)
                  << R"(,"ok":)" << (error ? "false" : "true");
        if (queue_id) std::cout << R"(,"queue_id":)" << queue_id;
        if (sequence) std::cout << R"(,"sequence":)" << sequence;
        if (submit_pc) std::cout << R"(,"submit_pc":)" << submit_pc;
        if (fence) std::cout << R"(,"fence":)" << fence;
        if (error) diagnostic_fields(std::cout, *error);
        std::cout << "}\n";
    }
};

enum class Mode { frames, diagnose, mixed, rdna, pixel, attributes };

int play(const char* path, Mode mode, Report& report, Address descriptors) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw Error{"capture_open_failed", 0};
    std::vector<uint8_t> bytes(std::max(max_capture_bytes, max_submission_bytes) + 1);
    input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (input.bad() || !input.eof()) throw Error{"capture_read_failed_or_oversize", 0};
    bytes.resize(input.gcount());

    auto publish = [](std::span<const uint8_t> data) {
        std::cout.write(reinterpret_cast<const char*>(data.data()), data.size());
        return std::cout.flush() ? 0 : 1;
    };
    if (mode == Mode::attributes) {
        const auto capture = decode_submission(bytes);
        std::vector<Snapshot> resources;
        for (const auto& r : capture.resources) resources.push_back({r.address, r.bytes});
        const auto packed = resolve_vertex_views(descriptors, resources).attributes();
        return publish(packed);
    }
    if (mode == Mode::rdna || mode == Mode::pixel) {
        std::vector<uint8_t> output;
        const auto capture = decode_submission(bytes);
        if (int rc = mode == Mode::rdna ? replay_rdna(capture, output) : replay_pixel(capture, output)) return rc;
        return publish(output);
    }
    if (mode == Mode::mixed) {
        Readback pixels;
        if (int rc = render_mixed(decode_submission(bytes), pixels)) return rc;
        return publish(pixels);
    }

    std::optional<MetalRenderer> renderer;
    auto consume = [&](const Frame& frame) {
        report.fence = frame.draw.fence;
        if (mode == Mode::diagnose) return 0;
        if (!renderer) renderer.emplace();
        Readback clear, pixels;
        if (int rc = renderer->render(frame.draw, frame.shaders, clear, pixels)) return rc;
        return publish(pixels);
    };

    if (bytes.size() >= 4 && std::string_view(reinterpret_cast<const char*>(bytes.data()), 4) == "PS5S") {
        const auto snapshot = decode_submission(bytes);
        report = {snapshot.origin == Origin::live ? "live" : "generated",
                  snapshot.queue_id, snapshot.sequence, snapshot.submit_pc};
        FrameQueue queue;
        return consume(submit_snapshot(queue, snapshot));
    }

    const auto capture = decode_capture(bytes);
    report = {"generated", capture.queue_id, capture.draws.size(), capture.draws.back().submit_pc};
    return replay(capture, consume);
}
}

#ifdef PS5_ARCHIVE_METAL
#include "archive_replay.hpp"
#endif

#ifdef PS5_ARCHIVE_SPIRV
int archive_draw_main(int, char**);
int archive_wave_main(int, char**);
#endif

int main(int argc, char** argv) {
#ifdef PS5_ARCHIVE_SPIRV
    if (argc >= 2 && std::string_view(argv[1]) == "--probe-spirv")
        return archive_draw_main(argc-1,argv+1);
    if (argc >= 2 && std::string_view(argv[1]) == "--probe-vertex-wave")
        return archive_wave_main(argc-1,argv+1);
#endif
#ifdef PS5_ARCHIVE_METAL
    if (argc == 3 && std::string_view(argv[2]) == "--probe-graphics")
        return archive_graphics::replay(argv[1]);
    const std::string_view probe = argc == 4 ? argv[2] : "";
    if (probe == "--probe-graphics-counter" || probe == "--probe-graphics-buffer" ||
        probe == "--probe-graphics-image") {
        using archive_graphics::OutputKind;
        const auto kind = probe == "--probe-graphics-counter" ? OutputKind::counter :
                          probe == "--probe-graphics-buffer" ? OutputKind::buffer : OutputKind::image;
        Address address{};
        const std::string_view arg(argv[3]);
        const auto end = arg.data() + arg.size();
        const auto [pos,error] = std::from_chars(arg.data(),end,address);
        if (error != std::errc{} || pos != end || !address) {
            std::cerr << "invalid_output_address\n";
            return 2;
        }
        return archive_graphics::replay(argv[1],address,kind);
    }
    if (argc == 3 && std::string_view(argv[2]) == "--check-graphics")
        return archive_graphics::scan(argv[1]);
#endif
    if (argc == 3 && std::string_view(argv[2]) == "--analyze-all")
        return offline_stream(argv[1], nullptr);
    if (argc == 5 && std::string_view(argv[2]) == "--render" && std::string_view(argv[3]) == "--output")
        return offline_stream(argv[1], argv[4]);
    if (argc == 4 && std::string_view(argv[2]) == "--probe-compute")
        return offline_stream(argv[1], nullptr, argv[3]);
    if (argc == 5 && std::string_view(argv[2]) == "--probe-dispatch")
        return offline_stream(argv[1], nullptr, argv[3], argv[4]);
    Mode mode = Mode::frames;
    Address descriptors{};
    const std::string_view option = argc == 3 ? argv[2] : "";
    if (option == "--diagnose") mode = Mode::diagnose;
    else if (option == "--compute-draw") mode = Mode::mixed;
    else if (option == "--rdna-compute") mode = Mode::rdna;
    else if (option == "--rdna-pixel") mode = Mode::pixel;
    else if (argc == 4 && std::string_view(argv[2]) == "--vertex-attributes") {
        mode = Mode::attributes;
        std::string_view arg(argv[3]);
        const bool hex = arg.starts_with("0x") || arg.starts_with("0X");
        if (hex) arg.remove_prefix(2);
        const auto end = arg.data() + arg.size();
        const auto [pos, error] = std::from_chars(arg.data(), end, descriptors, hex ? 16 : 10);
        if (error != std::errc{} || pos != end || !descriptors) {
            std::cerr << "invalid_descriptor_address\n";
            return 2;
        }
    } else if (argc != 2) {
        std::cerr << "usage: gpu_replay FILE_OR_DIRECTORY (--analyze-all | --render --output NEW_DIRECTORY | --probe-compute INDEX | --probe-dispatch INDEX WORD_OFFSET)\n"
                     "       gpu_replay CAPTURE [--diagnose | --compute-draw | --rdna-compute | "
                     "--rdna-pixel | --vertex-attributes ADDRESS]\n";
        return 2;
    }
    const bool diagnose = mode == Mode::diagnose;
    Report report;
    try {
        const int status = play(argv[1], mode, report, descriptors);
        if (diagnose) report.write();
        return status;
    } catch (const Error& error) {
        if (error.draw_index) {
            report.sequence = *error.draw_index + 1;
            report.submit_pc = error.submit_pc;
        }
        if (diagnose) report.write(&error);
        std::cerr << error.reason << " offset=" << error.offset << " address=" << error.address << '\n';
    } catch (const std::exception& error) {
        const Error failure{"replay_failed", 0};
        if (diagnose) report.write(&failure);
        std::cerr << error.what() << '\n';
    }
    return 1;
}
