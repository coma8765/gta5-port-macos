#include "gpu/bridge.hpp"
#include "gpu/capture.hpp"
#include "readback.hpp"
#include "mixed.hpp"
#include "diagnostics.hpp"

#include <algorithm>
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

int play(const char* path, bool diagnose, bool mixed, Report& report) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw Error{"capture_open_failed", 0};
    std::vector<uint8_t> bytes(std::max(max_capture_bytes, max_submission_bytes) + 1);
    input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (input.bad() || !input.eof()) throw Error{"capture_read_failed_or_oversize", 0};
    bytes.resize(input.gcount());

    auto publish = [](const Readback& pixels) {
        std::cout.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
        return std::cout.flush() ? 0 : 1;
    };
    if (mixed) {
        Readback pixels;
        if (int rc = render_mixed(decode_submission(bytes), pixels)) return rc;
        return publish(pixels);
    }

    std::optional<MetalRenderer> renderer;
    auto consume = [&](const Frame& frame) {
        report.fence = frame.draw.fence;
        if (diagnose) return 0;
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

int main(int argc, char** argv) {
    const bool diagnose = argc == 3 && std::string_view(argv[2]) == "--diagnose";
    const bool mixed = argc == 3 && std::string_view(argv[2]) == "--compute-draw";
    if (argc != 2 && !diagnose && !mixed) {
        std::cerr << "usage: gpu_replay CAPTURE [--diagnose | --compute-draw]\n";
        return 2;
    }
    Report report;
    try {
        const int status = play(argv[1], diagnose, mixed, report);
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
